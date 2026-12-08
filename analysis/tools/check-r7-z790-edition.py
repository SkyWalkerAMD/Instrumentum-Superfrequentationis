#!/usr/bin/env python3
"""Compare fixed OCTool 1.5.06 display observations with the public Z790 C++ capture decoders.

Pass --probe a build of analysis/tools/r3-boundary-probe.cpp linked to the current
octool_core. This reads complete in-memory captures. The C channel case uses only
the four previously successful Linux pages.
"""
import argparse
from collections import Counter, defaultdict
from copy import deepcopy
from dataclasses import dataclass
from functools import partial
import hashlib
import json
from pathlib import Path
import runpy
import subprocess


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
A, B, D = (runpy.run_path(str(TOOLS / f"replay-r7-z790-{letter}.py")) for letter in "abd")
BUILDS = {"elf": "linux-1506", "pe": "windows-1506"}
REFERENCE = ROOT / "docs/validation/r6-z790-a-rea.json"
REFERENCE_SHA = "557899eb53cf91a0c23de11320e5249d00fa29e102f1ca8443721ddab61ce81f"


def require(condition, message):
    if not condition:
        raise ValueError(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def encoded(data):
    return json.dumps(data, sort_keys=True, separators=(",", ":"), allow_nan=False).encode("ascii")


def board(action, inputs):
    return {"schema": 1, "board": "z790", "pci_vendor": 0x8086, "action": action, "inputs": inputs}


def field(control, **properties):
    return {"control": control, **properties}


def number(control, value, **properties):
    return field(control, raw=str(value), display=str(value), **properties)


@dataclass
class Case:
    edition: str
    group: str
    name: str
    capture: dict
    panel: str
    fields: list
    # Only the timing importer returns a structured snapshot instead of board fields.
    memory: bool = False

    @property
    def key(self):
        return f"{self.edition}/{self.group}/{self.name}"


def timings(image, cases):
    native = A["R6"]["load_page_harness"]()
    native.FIELDS = A["PREFIX"] + A["TAIL"]
    predicate = native.KMOD["Display"](image)
    example = json.loads((ROOT / "analysis/fixtures/r7-z790-a-self-refresh.json").read_bytes())
    words = [int(row["raw"], 16) for row in example["mmio_reads"]]
    for mode, bank, change in (("mapped", 0, False), ("mapped", 0, True), ("mapped", 1, False),
                               ("kmod", 0, False), ("kmod", 1, False), ("kmod", 1, True)):
        name = f"{mode}-mc{bank}" + ("-change-tZQOPER" if change else "")
        raw = words.copy()
        if change:
            # The next completed sample of the same E440 register differs in one tZQOPER bit.
            raw[12] ^= 1 << 13
        descriptors = {"offsets": [], "bits": [], "names": []}
        native.Machine = partial(A["TimingMachine"], seen=descriptors)
        observed = native.main_page(image, predicate, bank, mode, A["R6"]["good_inputs"](raw, mode))
        require(observed["set_text_executed"] and len(descriptors["names"]) == 26, f"original page {name}")
        capture = deepcopy(example)
        if bank:
            capture["rtl"][0], capture["rtl"][2] = capture["rtl"][2], capture["rtl"][0]
        fields = []
        for i, (value, record, label, offset, bits) in enumerate(zip(
                raw, observed["fields"], descriptors["names"], descriptors["offsets"], descriptors["bits"], strict=True)):
            require(record["confirmed"] and record["field"] == label and int(record["offset"], 16) == offset
                    and bits[0] == i, f"native row {name}/{i}")
            word = f"0x{value:08x}"
            item = {"field": label, "offset": f"0x{offset:08x}"}
            if mode == "mapped":
                item["raw"] = word
            else:
                item["kmod_result"] = {"request_status": "ok", "returned_word": f"0x{value:016x}",
                                       "completion_reads": ["0x0000000100000001", "0x0000000000000001"]}
            capture["mmio_reads"][i] = item
            shown = record["value"]
            fields.append({"name": label, "offset": item["offset"], "low": bits[2], "high": bits[1],
                           "accessor_return": word, "buffered": shown, "display": shown, "confirmed": True,
                           "original_line": f"{label:<50}{shown}\n"})
        cases.append(Case("elf", "A timing rows", name, capture, str(bank), fields, memory=True))


def core_reports(image, cases):
    types = [0x40, 0x20, 0x20, 0x40]
    targets = [7, 2, 9, 4]
    topologies = [("mixed", types), ("classes-swapped", [32, 64, 64, 32]),
                  ("all-P", [0x40] * 4), ("all-E", [0x20] * 4)]

    def topology(sample):
        data = {k: sample[k] for k in ("type_codes", "target_by_ordinal", "group_by_ordinal")}
        fields = []
        for i, (code, target, group) in enumerate(zip(data["type_codes"], data["target_by_ordinal"],
                                                      data["group_by_ordinal"], strict=True)):
            identity = f"{'P' if code == 64 else 'E'} / group {group} / target {target}"
            fields.append(field(f"topology_{i}", raw=hex(code), display=identity))
        return {"pci_device": 0xa700, "hedt_bdf": -1, **data}, fields

    def reads(events):
        return [{k: event[k] for k in ("command", "ordinal", "target", "ready_low")} for event in events]

    for name, classes in topologies:
        for ccp in (False, True):
            sample = A["detail"](image, classes, targets, [0x7654003c, 0x6543003c, 0x54320031, 0x43210038],
                                 [0x302, 0x302, 0x706, 0x203], [0x104, 0x502, 0x403, 0x702], ccp, 1)
            inputs, fields = topology(sample)
            inputs.update(ccp_support=ccp, reads=reads(sample["ratio_events"] + sample["granular_events"]))
            for section in ("ratio", "granular"):
                for base, i, label, value in sample[section + "_rows"]:
                    events = sample[section + "_events"]
                    raw = " / ".join(event["ready_low"] for event in events if event["ordinal"] == i)
                    fields.append(field(f"{section}_{i}", label=f"{base}{i}{label.rstrip()}",
                                        raw=raw, display=format(value, ".6g")))
            cases.append(Case("elf", "A core ratio", f"{name}-ccp{int(ccp)}",
                              board("core-ratio-report", inputs), "intel_report", fields))

    table_cases = [(f"group{count}-arl{int(arl)}-config{config}", types, targets, count, arl, config, 99.75)
                   for count in (1, 2) for arl, config in ((False, 1), (True, 0), (True, 1))]
    table_cases += [("all-P", [64] * 4, targets, 1, False, 1, 100.0),
                    ("two-format-blocks", [64, 32] * 6, [7, 2, 9, 4, 3, 14, 11, 6, 8, 0, 13, 5],
                     2, True, 1, 100.0)]
    for name, classes, selected, groups, arl, config, clock in table_cases:
        sample = A["table"](image, classes, selected, groups, arl, config, clock)
        inputs, fields = topology(sample)
        inputs.update(group_count=groups, arl=arl, first_config_word=config, bclk_mhz=clock,
                      reads=reads(sample["original_query_trace"]))
        fields.append(number("group_count", groups))
        for i, shown in enumerate(sample["formatted_frequency_fields"]):
            raw = " / ".join(e["ready_low"] for e in inputs["reads"] if e["ordinal"] == i)
            fields.append(field(f"frequency_{i}", raw=raw, display=str(shown)))
        cases.append(Case("elf", "A core frequency", name, board("core-frequency-report", inputs), "intel_report", fields))


def ocmb(image, edition, cases):
    common = {"source_build": BUILDS[edition], "pci_device": 0xa700, "hedt_bdf": -1}
    samples = [(f"sample-{i}", replies, limits) for i, replies, limits in B["scenarios"]()]
    for key, domain, index, value in (("only-ring-ready", "ring", -2, 40), ("only-ring-after", "ring", -1, 49),
                                      ("only-atom-ready", "atom", -2, 32), ("only-atom-after", "atom", -1, 37)):
        replies = deepcopy(samples[0][1])
        replies[domain][index] = (replies[domain][index] & ~255) | value
        samples.append((key, replies, samples[0][2]))

    def count(domain, events):
        return number(domain + "_reads_used", sum(e[:2] == [domain, "read"] for e in events), visible=False)

    def add(view, name, inputs, panel, rows):
        expected = [*rows, field("capture_state", raw=view, display="complete")]
        cases.append(Case(edition, "B " + view, name, board("ocmb-ring-atom-read", {**common, "view": view, **inputs}),
                          panel, expected))

    for name, replies, limits in samples:
        captures = {domain: {"poll": [f"0x{word:016x}" for word in values[:-1]], "after_ready": f"0x{values[-1]:016x}"}
                    for domain, values in replies.items()}
        reported = B["report_rows"](edition, image, replies)
        rows = []
        for domain, (label, value) in zip(("ring", "atom"), reported["rows"], strict=True):
            rows += [count(domain, reported["events"]), number(label.rstrip(), value, label=label)]
        add("report", name, captures, "intel_report", rows)
        member = B["panel_atom"](edition, image, replies)
        add("atom-panel", name, {"atom": captures["atom"]}, "intel_ctl",
            [count("atom", member["events"]), number("atom_panel_ratio", member["member_0x40"])])
        limited = B["limit_report"](edition, image, replies, limits)
        maximum, minimum = limited["max_then_min"]
        add("ring-report", name, {"ring": captures["ring"], "limit_word": limited["limit_capture"]}, "intel_report",
            [count("ring", limited["events_before_limit_read"]), number("ocmb_ring_candidate", limited["ocmb_candidate"]),
             number("ring_limit_max", maximum), number("ring_limit_min", minimum),
             number("reported_ring_ratio", limited["combined_report_candidate"])])
    for maximum, minimum in ((0, 0), (48, 24), (41, 26), (44, 44), (0, 33), (49, 0), (128, 32), (40, 192)):
        native = B["limit_vector"](edition, image, 0x1234000056780000 | maximum | (minimum << 8))
        upper, lower = native["max_then_min"]
        add("ring-vector", f"{maximum}-{minimum}", {"limit_word": native["capture"]}, "intel_report",
            [number("ring_limit_max", upper), number("ring_limit_min", lower)])


def channels(cases):
    data = REFERENCE.read_bytes().replace(b"\r\n", b"\n")
    require(digest(data) == REFERENCE_SHA, "four archived Linux observations have changed")
    layouts = json.loads(data)["mailbox_layouts"]
    require([p["target"] for p in layouts] == [1, 2, 3, 4], "channel identities")
    for layout in layouts:
        target, rows = layout["target"], layout["transactions"]
        require(len(rows) == layout["formatted_rows"] == 44, "expected complete archived page")
        first_rank = rows[-8]["field"]
        require(first_rank.startswith("Round Trip Latency ") and first_rank.endswith(" R0"), "channel identity")
        channel = first_rank[len("Round Trip Latency "):-len(" R0")]
        refresh = {"target": target, "rows": []}
        fields = [field("requested_target", raw=str(target), display=channel),
                  field("capture_state", raw=str(len(rows)), display="published"),
                  field("displayed_target", raw=str(target), display=channel)]
        for i, row in enumerate(rows):
            raw = f"0x{int(row['last_reply'], 16) & 0xffffffff:08x}"
            refresh["rows"].append({"label": row["field"], "ready_low": raw})
            fields.append(field(f"report_row_{i}", label=row["field"], raw=raw, display=str(row["formatted"])))
        capture = board("adl-times-channel-report", {"source_build": BUILDS["elf"], "refresh": refresh})
        cases.append(Case("elf", "C archived channels", channel, capture, "ADL Times", fields))


def vf_points(image, edition, cases):
    session = D["Session"](edition, image)
    common = {"cpu": "intel-06_b7", "pci_device": 0xa700, "source_build": BUILDS[edition]}
    session.invoke("menu_meta", session.alloc(0x100), 0, 9, 0)

    def scans(stage, domain):
        return {s["origin"]: s for s in session.sweeps if (s["stage"], s["domain"]) == (stage, domain)}

    def sweep(sample):
        points = []
        for point in sample["points"]:
            _, _, ready, later, read_count, _, _ = point
            row = {"busy": read_count - 1 - int(later is not None), "ready": ready}
            if later is not None:
                row["after_ready"] = later
            points.append(row)
        return {"points": points}

    def scan_fields(sample):
        prefix = sample["domain"] + "." + sample["origin"]
        return [number(prefix + ".reads", sum(p[4] for p in sample["points"]), visible=False),
                number(prefix + ".rows", len(sample["native_returned_ratio_mv"]), visible=False)]

    def list_fields(stage, domain, scan):
        publication, = (p for p in session.publications if (p["domain"], p["stage"]) == (domain, stage))
        result = []
        for point, text in zip(scan["points"], publication["rows"], strict=True):
            result.append(field(f"{domain}.listWidget.{point[0]}", raw=point[3] or point[2], display=text, visible=True))
        result.append(number(domain + ".selected_row", publication["selected_row"], visible=True))
        return result

    menu_inputs, menu_fields = dict(common), []
    shown_domains = [e[1] for e in session.events if e[0] == "menu" and e[2] == "show_window"]
    require(shown_domains == ["core", "ring"], "native menu domain order")
    for domain in shown_domains:
        source = scans("menu", domain)
        events = [e for e in session.events if e[:2] == ["menu", domain]]
        title, = (e[3] for e in events if e[2] == "title")
        show_count, = (e[3] for e in events if e[2] == "show_me")
        menu_inputs[domain] = {k: sweep(v) for k, v in source.items()}
        menu_fields += scan_fields(source["menu"]) + [field(domain + ".title", display=title)]
        if any(e[2:4] == ["combo_hidden", True] for e in events):
            menu_fields.append(field(domain + ".domain_selector", display="hidden", visible=False))
        if "constructor" in source:
            menu_fields += scan_fields(source["constructor"])
        menu_fields += [number(domain + ".show_me.1", show_count)] + scan_fields(source["list"])
        menu_fields += list_fields("menu", domain, source["list"])
        require(any(e[2] == "show_window" for e in events), "original VF window was not shown")
        menu_fields.append(field(domain + ".window", visible=False))
    menu_fields.append(field("capture_state", raw="VF Points", display="complete"))
    cases.append(Case(edition, "D VF menu", "both domains", board("vf-points-list", menu_inputs), "VF Points", menu_fields))
    for domain in ("core", "ring"):
        before = session.source_count.copy()
        previous = len(session.rows[domain])
        session.stage = "refresh"
        panel, = (address for address, name in session.panels.items() if name == domain)
        session.invoke(domain + "_meta", panel, 0, 0, 0)
        first, second = (e[3] for e in session.events if e[:3] == ["refresh", domain, "show_me"])
        removed = session.source_count["delete_first"] - before["delete_first"]
        require(removed == session.source_count["detach_first"] - before["detach_first"], "native Refresh clearing")
        sample = scans("refresh", domain)["list"]
        calls = [e[2] for e in session.events if e[:2] == ["refresh", domain]]
        require(calls == ["show_me", "show_me", "enumerate", "select"], "native Refresh publication order")
        fields = [number(domain + ".show_me.1", first), number(domain + ".cleared_rows", removed),
                  number(domain + ".show_me.2", second)] + scan_fields(sample) + list_fields("refresh", domain, sample)
        fields.append(field("capture_state", raw="Refresh", display="complete"))
        inputs = {**common, "domain": domain, "previous_rows": previous, "list": sweep(sample)}
        cases.append(Case(edition, "D VF Refresh", domain, board("vf-points-refresh", inputs),
                          "vfpoints" if domain == "core" else "vfpoints_ring", fields))
    return {"menu_entries": 1, "refresh_entries": 2, "enumerations": len(session.sweeps),
            "point_requests": sum(len(s["points"]) for s in session.sweeps),
            "captured_reply_reads": sum(p[4] for s in session.sweeps for p in s["points"]),
            "list_publications": len(session.publications), **session.source_count}


def source_windows(image, edition):
    spans = {}
    if edition == "elf":
        spans["A"] = {"timings_adl": (0x8aa9e0, 0x61de), "refresh2": (0x263ea0, 0x4667),
                      "refresh": (0x325150, 0x5c0d), "granular_correction": (0x381e80, 0x2c7)}
    spans["B"] = {name: B["SPANS"][edition][name] for name in (
        "ring_get", "atom_get", "ring_atom_report", "atom_panel", "ratio_cache", "limit_candidate", "limit_report")}
    spans["D"] = {name: D["SPANS"][edition][name] for name in (
        "menu", "core_enum", "ring_enum", "core_ctor", "ring_ctor", "core_show", "ring_show", "core_refresh", "ring_refresh")}
    base = 0 if edition == "elf" else D["BASE"]
    return {track: {name: {"rva": hex(start), "size": size, "sha256": digest(image.read(base + start, size))}
                    for name, (start, size) in items.items()} for track, items in spans.items()}


def run_probe(probe, case):
    route = "z790" if case.memory else "board"
    raw = subprocess.run([str(probe), route], input=encoded(case.capture), capture_output=True, check=True,
                         timeout=30).stdout.decode("utf-8").splitlines()
    if case.memory:
        require(len(raw) == 2, f"{case.key}: timing probe output")
        page = json.loads(raw[1])
        return int(raw[0]), str(page.get("controller")), page.get("fields", []), page
    code, panel = raw[0].split("\t", 1)
    fields = []
    for line in raw[2:]:
        control, label, value, display, visible = line.split("\t")
        require(visible in ("0", "1"), f"{case.key}: visibility flag")
        fields.append(dict(control=control, label=label, raw=value, display=display, visible=visible == "1"))
    return int(code), panel, fields, {}


def compare(probe, cases):
    groups, outputs, inputs = defaultdict(Counter), {}, {}
    for case in cases:
        require(case.key not in outputs, "duplicate scenario identity")
        measured = groups[(case.edition, case.group)]

        def equal(key, actual, expected):
            if actual != expected or type(actual) is not type(expected):
                raise ValueError(f"{case.key}/{key}: expected {expected!r}, observed {actual!r}")
            measured["scalar_comparisons"] += 1

        code, panel, rows, page = run_probe(probe, case)
        equal("decoder error", code, 0)
        equal("controller" if case.memory else "panel", panel, case.panel)
        equal("row count", len(rows), len(case.fields))
        if case.memory:
            equal("text published", page["set_text_observed"], True)
            equal("offline", page["offline"], True)
        for i, (row, expected) in enumerate(zip(rows, case.fields, strict=True)):
            for key, value in expected.items():
                equal(f"row {i}/{key}", row[key], value)
        measured["cpp_captures"] += 1
        measured["ordered_fields"] += len(rows)
        measured["fresh_original_scenarios" if case.group != "C archived channels"
                 else "reused_original_scenarios"] += 1
        outputs[case.key] = {row["name" if case.memory else "control"]: row for row in rows}
        inputs[case.key] = case.capture
    return groups, outputs, inputs


def relationships(outputs):
    checks = []

    def changed(group, left, right, only, edition):
        before, after = (outputs[f"{edition}/{group}/{name}"] for name in (left, right))
        require(before.keys() == after.keys(), f"inputs changed field layout for {group}")
        changes = [key for key in before if before[key]["display"] != after[key]["display"]]
        require(changes == only, f"field change for {edition}/{group}/{right}: {changes}")
        checks.append({"edition": edition, "group": group, "before": left, "after": right, "changed_displays": changes})

    for name in ("mapped-mc0", "kmod-mc1"):
        changed("A timing rows", name, name + "-change-tZQOPER", ["tZQOPER"], "elf")
    for edition in BUILDS:
        for domain in ("ring", "atom"):
            for sample in ("ready", "after"):
                affected = (sample == "ready") == (edition == "elf")
                changed("B report", "sample-0", f"only-{domain}-{sample}",
                        [f"Rd_150max_{domain}_ratio"] if affected else [], edition)
    return checks


def edition_pairs(outputs, inputs):
    stats = defaultdict(Counter)
    for key, linux_input in inputs.items():
        edition, group, name = key.split("/", 2)
        other = f"pe/{group}/{name}"
        if edition != "elf" or other not in inputs:
            continue
        windows_input = inputs[other]
        if ({k: v for k, v in linux_input["inputs"].items() if k != "source_build"} !=
                {k: v for k, v in windows_input["inputs"].items() if k != "source_build"}):
            stats[group]["edition_specific_capture_inputs"] += 1
            continue
        stats[group]["identical_capture_except_source_build"] += 1
        # Consumed-read indicators are separate from the originally displayed numbers.
        def visible(case):
            return [(f["control"], f["label"], f["display"]) for f in outputs[case].values() if f["visible"]]

        outcome = "equal_visible_displays" if visible(key) == visible(other) else "different_visible_displays"
        stats[group][outcome] += 1

    vf = {}
    for stage, name in (("D VF menu", "both domains"), ("D VF Refresh", None)):
        for domain in ("core", "ring"):
            by_edition = {}
            for edition in BUILDS:
                key = f"{edition}/{stage}/{name or domain}"
                rows = outputs[key]
                by_edition[edition] = [v for k, v in rows.items() if k.startswith(domain + ".listWidget.")]
            equal_raw = sum(left["raw"] == right["raw"] for left, right in zip(*by_edition.values(), strict=True))
            equal_text = sum(left["display"] == right["display"] for left, right in zip(*by_edition.values(), strict=True))
            vf[f"{stage}/{domain}"] = {"ordered_rows": len(by_edition["elf"]), "equal_consumed_raw_words": equal_raw,
                                       "equal_display_texts": equal_text}
    return {"complete_capture_pairs": {g: dict(sorted(s.items())) for g, s in sorted(stats.items())},
            "VF_row_pairs_including_edition_specific_scans": vf}


def witnesses(outputs):
    def displays(edition, group, name, keys):
        rows = outputs[f"{edition}/{group}/{name}"]
        return [rows[key]["display"] for key in keys]

    result = {"A_same_inputs_with_P_E_exchanged": {
        name: displays("elf", "A core ratio", name + "-ccp1", ["ratio_0", "ratio_1"])
        for name in ("mixed", "classes-swapped")}, "C_archived_pages": {}, "B_ring_atom": {}, "D_point_3": {}}
    for key, fields in outputs.items():
        if "/C archived channels/" in key:
            row = fields["report_row_43"]
            result["C_archived_pages"][fields["displayed_target"]["display"]] = {
                "target": fields["displayed_target"]["raw"], "first_TCL": fields["report_row_0"]["display"],
                "last": [row["label"], row["display"]]}
    for edition in BUILDS:
        controls = ["Rd_150max_ring_ratio", "Rd_150max_atom_ratio", "ring_reads_used", "atom_reads_used"]
        result["B_ring_atom"][edition] = dict(zip(controls, displays(edition, "B report", "sample-0", controls), strict=True))
        row = {}
        for domain in ("core", "ring"):
            item = domain + ".listWidget.3"
            row[domain] = {key: [source[item]["raw"], source[item]["display"]] for key, source in (
                ("menu", outputs[f"{edition}/D VF menu/both domains"]),
                ("refresh", outputs[f"{edition}/D VF Refresh/{domain}"]))}
        result["D_point_3"][edition] = row
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--elf", type=Path, help="verified extracted octool-linux/octool")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    images = B["ORIGINAL"]
    paths = {"elf": args.elf or A["ZipMember"](args.linux_zip), "pe": args.windows}
    cases, sources, vf_counts = [], {}, {}
    for edition, path in paths.items():
        image = images["Image"](path, images["ELF_SHA" if edition == "elf" else "PE_SHA"])
        sources[edition] = {"sha256": digest(image.data), "regions": source_windows(image, edition)}
        if edition == "elf":
            timings(image, cases)
            core_reports(image, cases)
            channels(cases)
        ocmb(image, edition, cases)
        vf_counts[edition] = vf_points(image, edition, cases)
    groups, outputs, inputs = compare(args.probe.resolve(), cases)
    checks = relationships(outputs)
    totals = sum(groups.values(), Counter())
    totals["different_cpp_inputs"] = len({encoded(item) for item in inputs.values()})
    totals["checked_file_backed_regions"] = sum(len(group) for source in sources.values() for group in source["regions"].values())
    totals["separate_changed_input_checks"] = len(checks)
    record = {
        "schema": "octool.r7.z790.edition.v1", "baseline": "ef08469", "status": "passed", "hardware_accessed": False,
        "source_images": sources, "original_C_reference": {"file": REFERENCE.relative_to(ROOT).as_posix(),
                                                           "sha256_lf": REFERENCE_SHA, "linux_pages": 4,
                                                           "numeric_rows": 176, "new_original_executions": 0},
        "counts": dict(sorted(totals.items())), "by_edition_and_view": {
            edition: {view: dict(sorted(stats.items())) for (abi, view), stats in sorted(groups.items()) if abi == edition}
            for edition in BUILDS},
        "D_original_subcounts": vf_counts, "edition_pairs": edition_pairs(outputs, inputs),
        "changed_input_checks": checks, "display_examples": witnesses(outputs),
        "compared_inputs_sha256": digest(encoded(inputs)),
        "ordered_cpp_fields_sha256": digest(encoded({k: list(rows.values()) for k, rows in outputs.items()})),
        "method": [
            "Fresh read-only ELF observations for A and ELF/PE observations for B and D run in Unicorn. Normal synthetic returned words, Qt/stream calls and OS boundaries are in memory. Every case invokes a separate C++ public memory or board importer process.",
            "A observes original field labels, bounds, input offsets, displayed numbers, fixed-width lines and final setText on six complete timing pages. Ratio and frequency captures link individual report GETs to ordinal and target. Granular and ratio columns use the observed stream operands at six significant digits. The frequency text comes from the original formatter.",
            "B compares the two-row report, the Atom panel member, the maximum/minimum vector and the independently clamped ring report candidate. Every source scenario is counted once, including the linked native instruction windows for the ring candidate. The member comparison ends at the captured stored value.",
            "C uses the complete successful R6 Linux results. Each of four raw-reply inputs goes through the current C++ channel decoder, with all 44 original label/value pairs and their order compared. This track performs no further native C investigation.",
            "D executes the menu once and then the two populated-domain Refresh slots for each edition. Product inputs keep each menu, constructor and list scan separate. The comparisons cover native returned row counts, consumed replies, original list insertion text, initial selection, clearing and both Refresh calls.",
            "Fresh original scenarios count completed invocations. Changing a reply outside the selected view can repeat a getter's inputs. Different C++ inputs count distinct complete documents. Scalar comparisons count individual field attributes, ordered identities, counts and decoder status. The separate changed-input checks compare sets of changed displayed fields. Source regions and VF subcounts are supplemental.",
        ],
        "outstanding": [
            "A timing rows and per-core report arithmetic have Linux fixed-source evidence. Equivalent Windows numeric fields and report formatting remain unverified.",
            "C Windows numeric-row parity and the numeric editor remain unresolved. All C numeric evidence is from the four prior Linux displays.",
            "The synthetic ARL/CCP gates, hardware capabilities, electrical behavior and live board acceptance remain unverified.",
        ],
        "reproduce": {"probe": "analysis/tools/r3-boundary-probe.cpp linked to the current octool_core",
                      "command": "python -B analysis/tools/check-r7-z790-edition.py --probe <probe> --check docs/validation/r7-z790-edition.json",
                      "inputs": ["dist/octool-linux.zip!octool-linux/octool", "../octool-windows/Tool.exe"]},
    }
    payload = (json.dumps(record, indent=2, allow_nan=False) + "\n").encode()
    if args.output:
        args.output.write_bytes(payload)
    if args.check:
        require(args.check.read_bytes().replace(b"\r\n", b"\n") == payload, "published report differs")
    print(json.dumps(dict(sorted(totals.items())), sort_keys=True))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Rebuild the R7 coverage ledger from the original inventories and the product.

    python analysis/tools/check-r7-coverage.py --check

Run from any directory. This tool reads published evidence and source only.
It measures coverage, not additional original executions or hardware tests.
"""

import argparse
from collections import Counter, defaultdict
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[2]
VALIDATION = "docs/validation/"
REPORT = ROOT / VALIDATION / "r7-coverage.json"
BOARDS = ("wrx90", "w790", "w890", "trx50", "z790", "x870e")
STATES = ("recovered", "hardware_only", "partial", "untouched")
R, H, P, U = STATES
IMPLEMENTATION = "ae3f0e18e069431663eeaf993e9e42478bb10169"
PRODUCT_FINGERPRINT = "436094b6f837b7a8f27121041145e70a37d778e3af9e17b3e3654552c5067b3a"


def read_json(path):
    return json.loads((ROOT / path).read_text(encoding="utf-8-sig"))


def text(path):
    return (ROOT / path).read_text(encoding="utf-8")


def report(name):
    return VALIDATION + name + ".json"


def read(name):
    return read_json(report(name))


def track(board, letter, generation=7):
    return [report(f"r{generation}-{board}-{letter}-{kind}") for kind in ("rea", "sim")]


def counts(statuses):
    values = Counter(statuses)
    return {"total": sum(values.values()), **{state: values[state] for state in STATES}}


def percent(result):
    return {key: round(100 * result[key] / result["total"], 2) for key in STATES} if result["total"] else {}


class Ledger:
    def __init__(self):
        self.groups = {}
        self.items = {}

    def group(self, identifier, boards, status, meaning, paths):
        if identifier in self.groups or status not in STATES:
            raise ValueError(identifier)
        for path in paths:
            if not (ROOT / path).is_file():
                raise FileNotFoundError(path)
        self.groups[identifier] = {"boards": boards.split(), "status": status,
                                   "measured_outcome_or_gap": meaning, "evidence": paths}
        return identifier

    def add(self, key, label, group):
        if key in self.items or group not in self.groups:
            raise ValueError((key, group))
        self.items[key] = [label, group]

    def summary(self):
        def selected(board):
            return [self.groups[group]["status"] for _, group in self.items.values()
                    if not board or board in self.groups[group]["boards"]]
        by_board = {board: counts(selected(board)) for board in (*BOARDS, "shared")}
        unique = counts(selected(None))
        if any(not any(value[1] == group for value in self.items.values()) for group in self.groups):
            raise ValueError("Empty evidence group")
        return {"by_board": by_board, "unique": unique, "unique_percent": percent(unique),
                "sum_of_board_and_shared_memberships": sum(row["total"] for row in by_board.values()),
                "groups": self.groups, "items": self.items}


def forms(inventories):
    """Identify controls by original class and objectName, never by a caption alone."""
    result = {}
    for board in ("wrx90", "w790", "w890", "trx50"):
        for name, panel in inventories[board]["panels"].items():
            objects = {}
            for o in panel.get("objects", panel.get("widgets")):
                ident = o.get("name", o.get("object"))
                kind = o.get("qt_type", o.get("qt_class", o.get("class", o.get("type"))))
                if kind in ("QLineEdit", "QComboBox", "QCheckBox", "QPushButton"):
                    if ident in objects:
                        raise ValueError((name, ident))
                    objects[ident] = kind
            if name in result:
                if objects != result[name]["objects"]:
                    raise ValueError("Independent inventories disagree on " + name)
                result[name]["boards"].append(board)
            else:
                result[name] = {"boards": [board], "objects": objects}
    return result


def intel_board_controls(ledger, inventories, controls):
    w = "w790"
    inv = report("r7-w790-inventory")
    panels = inventories[w]["panels"]
    for row in panels["w790_mb"]["functional_rows"]:
        key = row["track"]
        group = "w790-board-" + key.replace(" ", "-")
        if group not in ledger.groups:
            evidence = {"A": track(w, "a"), "B": track(w, "b"), "D": track(w, "d"),
                        "R6 B": track(w, "b", 6), "R4 B": track(w, "b", 4),
                        "R3–R5": [report("r3-w790-bc-panel"), report("r5-w790-b-rea"),
                                   report("r5-w790-b-sim"), report("r5-w790-adversarial")]}[key]
            ledger.group(group, w, R, "Ordinary requested edit or independent displayed readback on the recorded "
                         "motherboard row. Evidence bounds the numeric input and edition.", [inv, *evidence])
        ledger.add("w790_mb/" + row["input"], row["caption"], group)
    g = ledger.group("w790-vrm", w, R, "Independent VRM panel. Normal four-row controls and selected Apply "
                     "requests/readbacks in the fixed R6/R7 captures, including the original row aliases.",
                     [inv, *track(w, "a", 6), *track(w, "c")])
    for row in panels["w790_vrm_module"]["functional_rows"]:
        for item in row["controls"]:
            ledger.add("w790_vrm_module/" + item["control"], row["row_title"] + " / " + item["caption"], g)
        ledger.add("w790_vrm_module/" + row["apply"], row["row_title"] + " / Apply", g)
    for control, title, status, scope, evidence in [
            ("pushButton", "First Apply", P, "The four controller rails are composed. MC_VCCD and three EC rails "
             "have independent projections. The eight-field end-to-end click remains open.",
             [*track(w, "a"), *track(w, "b"), "gui/core/r7_w790_platform.cpp", *track(w, "b", 6)]),
            ("pushButton_2", "Second Apply", R, "Eight-field Linux Apply order, notification and independent "
             "readback on the two recorded targets.", [report("r5-w790-adversarial"), *track(w, "b", 5)]),
            ("pushButton_7", "Apply BCLK", R, "Two-channel GUI request and independently captured explicit refresh "
             "on the finite near-100 MHz inputs in both editions.", track(w, "d"))]:
        g = ledger.group("w790-" + control, w, status, scope, [inv, *evidence])
        ledger.add("w790_mb/" + control, title, g)

    w = "w890"
    inv = report("r7-w890-inventory")
    panels = inventories[w]["panels"]
    g = ledger.group("w890-board-v", w, R, "Six normal voltage requests at the typed controller boundary "
                     "and independent returned labels on the two builds.", [inv, *track(w, "d"), *track(w, "a")])
    for row in read("r7-w890-d-sim")["rows"]:
        ledger.add("w890_mb/" + row["edit"], row["caption"], g)
    mb = panels["w890_mb"]
    for i, (name, status, meaning, refs) in enumerate([
            ("ll", R, "Four ordinary load-line edit requests and independent readbacks.", track(w, "c")),
            ("ec", P, "Five direct EC rows have both editions' published readback. The complete editing/writer "
             "body lies outside the six-controller-row capture.", track(w, "b") + track(w, "d")),
            ("ocp", R, "Four original OCP edit requests and readback fields over captured replies.",
             track(w, "b", 5))]):
        record = mb["baseline_coverage"][[2, 4, 5][i]]
        g = ledger.group("w890-board-" + name, w, status, meaning, [inv, *refs])
        for ident in record["controls"]:
            if ident.startswith("lineEdit"):
                ledger.add("w890_mb/" + ident, name.upper() + " / " + ident, g)
    g = ledger.group("w890-hidden-clock", w, P, "The original constructor hides both clock editors and the "
                     "button. Its empty callback is known. There is no equivalent normal clock action in "
                     "the W890 importer.", [inv, "gui/core/board_panel.cpp"])
    for ident in ("d1_5", "d1_6", "pushButton_7"):
        ledger.add("w890_mb/" + ident, "Hidden BCLK / " + ident, g)
    for button, name, reason, evidence in [
            ("pushButton", "Primary Apply", "Six controller operations are replayed. The five direct-EC "
             "write bodies remain open.", track(w, "d")),
            ("pushButton_2", "Secondary Apply", "Load-line and OCP groups are represented independently. "
             "The entire combined click and physical target state are not established by those groups.",
             track(w, "c") + track(w, "b", 5)),
            ("pushButton_3", "Dis OCP", "The original delegates to a controller. Its effect is left opaque.",
             [report("r7-w890-inventory")])]:
        g = ledger.group("w890-" + button, w, P, reason, [inv, *evidence])
        ledger.add("w890_mb/" + button, name, g)
    for row in panels["w890_vrm_module"]["rows"]:
        mc = row["domain"].startswith("MC_")
        group = "w890-vrm-" + ("mc" if mc else "rail")
        if group not in ledger.groups:
            refs = track(w, "a", 5) if mc else track(w, "b", 6)
            ledger.group(group, w, R, "The selected row has seven input controls and one Apply button. "
                         "Normal row edit, returned vector and publication in the covered paths are measured "
                         "independently of electrical acceptance.",
                         [inv, *refs, *track(w, "a")])
        for ident in row["inputs"] + [row["button"]]:
            ledger.add("w890_vrm_module/" + ident, row["domain"] + " / " + ident, group)
    for panel in ("w790_mb", "w790_vrm_module", "w890_mb", "w890_vrm_module"):
        if set(controls[panel]["objects"]) != {k.split("/")[1] for k in ledger.items if k.startswith(panel + "/")}:
            raise ValueError("Incomplete original control accounting in " + panel)


def tr5_controls(ledger, inventories, controls):
    tr = report("r7-trx50-inventory")
    wr = report("r7-wrx90-inventory")
    for panel, form in inventories["trx50"]["panels"].items():
        named = panel == "tr5_mb2"
        boards = "wrx90 trx50" if named else "trx50"
        for row in form["rows"]:
            second = row["section"] == "second_apply"
            group = panel + "-" + row["section"]
            if group not in ledger.groups:
                if named:
                    refs = [tr, wr, report("r3-trx50-full-refresh"), *track("wrx90", "c"), *track("trx50", "d")]
                    meaning = "Named row identity, normal common readback label/edit publication on ELF and PE. " \
                              "The host edit/readback can disagree with a physical setting."
                    status = R
                elif second:
                    refs = [tr, *track("trx50", "b", 6), *track("trx50", "c")]
                    meaning = "Eight normal fallback edit sources and feedback at recorded ELF/PE boundaries."
                    status = R
                else:
                    refs = [tr, *track("trx50", "a"), *track("trx50", "b")]
                    meaning = "Fallback first Apply has a twelve-field Linux replay. Windows first-Apply " \
                              "equivalence still lacks an original functional trace."
                    status = P
                ledger.group(group, boards, status, meaning, refs)
            ledger.add(panel + "/" + row["edit_widget"], row["caption"], group)
        for ids, suffix, status, meaning, refs in (
            (["d1_5", "d1_6", "pushButton_7"], "clock", R, "Normal captured clock editing/readback. On "
             "the named form the registered Apply BCLK slot is Windows-only. Presence of its Linux button "
             "does not establish a Linux handler.", track("wrx90", "b", 6) if named else track("trx50", "a", 5)),
            (["checkBox"], "enable", R if named else P, "Named Enable request and independent readback are "
             "observed. On the fallback panel the Windows first-Apply path remains open.",
             [report("tr5-first-enable"), *track("wrx90", "b", 5)] if named else track("trx50", "b")),
            (["pushButton"], "first-button", P, "The known single-edition and suboperation replays do not "
             "establish full primary-click behavior for both editions.",
             [report("tr5-first-apply-fields"), *track("wrx90", "b", 5)] if named else track("trx50", "b")),
            (["pushButton_2"], "second-button", P if named else R,
             "The named Windows click publishes feedback ahead of the modal on a different path from Linux. "
             "The fallback normal edit/feedback slot has a separate two-edition comparison.",
             track("trx50", "a", 6) if named else track("trx50", "c"))):
            g = ledger.group(panel + "-" + suffix, boards, status, meaning, [tr, *refs])
            for ident in ids:
                ledger.add(panel + "/" + ident, ident, g)
    g = ledger.group("ecram-bank", "wrx90", R, "Read-only bank selection and complete/pending page publication "
                     "from the supplied sample boundaries.", [wr, *track("wrx90", "b"), *track("wrx90", "d")])
    ledger.add("rw_ecram/lineEdit_3", "Bank Hex", g)
    g = ledger.group("ecram-write-ui", "wrx90", P, "Original offset/value/button geometry, captions and "
                     "dispatch exist. The fixed-file viewer implements reading. Arbitrary writes are outside "
                     "the modeled product operation.", [wr, "gui/core/r7_wrx90_b.cpp"])
    for ident in ("lineEdit", "lineEdit_2", "pushButton_2"):
        ledger.add("rw_ecram/" + ident, {"lineEdit": "Offset Hex", "lineEdit_2": "Value Hex",
                                         "pushButton_2": "Write"}[ident], g)
    for name in ("tr5_mb", "tr5_mb2", "rw_ecram"):
        if set(controls[name]["objects"]) != {k.split("/")[1] for k in ledger.items if k.startswith(name + "/")}:
            raise ValueError("Incomplete original control accounting in " + name)
    companions = inventories["trx50"]["menu"]["fallback_shown_windows"]
    g = ledger.group("tr5-companion-bodies", "trx50", U, "The fallback menu/constructor shows these extra "
                     "native windows. The two sibling VRM windows instantiate the same class. Their names, "
                     "constructors, or callback dispatch have been inventoried; their own tuner control "
                     "behavior has no product panel, control fixture, or functional body replay.",
                     [tr, "docs/legacy-qt-callbacks.md", "docs/legacy-menu-routing.md",
                      "gui/core/r7_global_route.cpp", "gui/core/board_panel.cpp", "gui/main.cpp"])
    for window in sorted({row["window"] for row in companions}):
        ledger.add("tr5-fallback/companion-payload/" + window, window + " tuner controls", g)


def z790_outcomes(ledger, inventory):
    w = "z790"
    inv = report("r7-z790-inventory")
    g = ledger.group("z790-intel-controls-clicks", w, P, "The fourteen original button-to-slot bindings "
                     "are known. The public offset, ratio, ring, V/F and profile projections cover only "
                     "parts of the original click operations, including Write's 19-way selection.",
                     [inv, "docs/platform-controls.md", *track(w, "b"),
                      report("r7-global-profiles-sim")])
    for button in inventory["intel_controls_buttons"]:
        ledger.add("intel_ctl/" + button["qt_name"], button["caption"], g)
    for name, rows, status, rationale, refs in [
            ("ratio", [5, 6], R, "Captured R6 Linux per-core/current report and ordinary Write selection.",
             track(w, "b", 6)),
            ("tvb", [17, 18], R, "Captured R5 Linux TVB request/report and covered field feedback.",
             track(w, "b", 5)),
            ("ring-atom", [7, 8, 9, 10], R, "R7 normal slot selection, typed target request and independent "
             "report bits in both editions. The physical setter body is outside this output.", track(w, "b")),
            ("other", [0, 1, 2, 3, 4, 11, 12, 13, 14, 15, 16], P, "Selection, caption and editor visibility "
             "are observed. Independent B7 controls do not prove the original Write-slot behavior.", [inv])]:
        group = ledger.group("intel-ctl-selector-" + name, w, status, rationale, [inv, *refs])
        for index in rows:
            row = inventory["settings"][index]
            if row["index"] != index:
                raise ValueError("Reordered Settings selector")
            ledger.add("intel_ctl/domain_2/" + str(index), row["label"], group)

    mmio = inventory["timings_adl_elf"]
    known = {row: generation for generation, rows in mmio["previous_explicit_original_row_groups"].items()
             for row in rows}
    known["tREFi"] = "R6"  # Separate E43C original/paired mailbox read.
    for row in read("r7-z790-a-sim")["entry_points"]["timings"]["new_rows"]:
        if row["label"] in known:
            raise ValueError(row)
        known[row["label"]] = "R7"
    for generation in ("R4", "R5", "R6", "R7", "unmatched"):
        matched = generation != "unmatched"
        refs = track(w, "a", int(generation[1:])) if matched else [inv, "gui/core/intel_memory.cpp"]
        ledger.group("adl-mmio-" + generation, w, R if matched else P,
                     "Original ELF formatter field has a dedicated, verified product capture." if matched else
                     "Captured as a numeric row on original Linux pages. No row-specific equivalence "
                     "credited in the audited original-formatter import. The independent generic register "
                     "decoder has different sourcing/publication.", [inv, *refs])
    fields = sum(mmio["page_groups_in_original_order"], [])
    if not set(known).issubset(fields):
        raise ValueError("Original MMIO row identity changed")
    for ordinal, field in enumerate(fields):
        ledger.add("intel_memtime/timings_adl/" + str(ordinal), field, "adl-mmio-" + known.get(field, "unmatched"))
    g = ledger.group("adl-mailbox-output", w, R, "One completed Linux ADL Times row position on a selected "
                     "channel. All four channels' labels/values were checked, 44 positions counted once. "
                     "A short-capture retention rule is port behavior.", [inv, *track(w, "c"), report("r6-z790-a-rea")])
    for index, row in enumerate(inventory["timings_adl3_elf"]["rows_target_1"]):
        ledger.add("intel_adl_memtime/timings_adl3/" + str(index),
                   row["field"].replace("MC0 CH0", "selected channel"), g)
    g = ledger.group("adl-open", w, P, "The Linux and PE publication sites are known. Windows row/field "
                     "semantics and the numeric editor's stored-name/descriptor associations are unresolved.",
                     [inv, *track(w, "c")])
    ledger.add("adl_timings/windows-report", "Windows field-level formatting and publication", g)
    ledger.add("adl_timings/numeric-editor", "Numeric edit and stored-name/descriptor binding", g)
    g = ledger.group("intel-report-columns", w, R, "Completed Linux ratio/frequency column operands and "
                     "formatting. Other columns and final report publication have no credit.", track(w, "a"))
    for name in ("core-ratio-report", "core-frequency-report"):
        ledger.add("intel_report/" + name, name, g)
    g = ledger.group("intel-vf-enumeration", w, R, "Read-only successful point enumeration/list publication "
                     "for the client branch, in both editions.", track(w, "d"))
    for name in ("core", "cache"):
        ledger.add("intel-vf-points/" + name, name + " domain point list", g)


def x870e_outcomes(ledger, inventory):
    w = "x870e"
    inv = report("r7-x870e-inventory")
    prior = inventory["pm_common"]["rows"]
    added = read("r7-x870e-b-sim")
    old_indices = {row["index"] for row in prior}
    new_indices = set(added["new_indices"])
    if old_indices & new_indices or len(old_indices) != inventory["pm_common"]["distinct_classified_common_words"]:
        raise ValueError("Duplicate PM common-word interpretation")
    for group, refs in (("known", [inv, "docs/amd-granite-semantics.md", *track(w, "b", 6)]),
                        ("r7", track(w, "b"))):
        for suffix, status, claim in [
                ("unit", R, "Specific producer/encoding and software unit are identified; physical accuracy "
                 "or rail identity is a distinct observation."),
                ("raw", P, "The producer or stored software quantity is identified. Independent physical "
                 "units/meaning for this quantity remain open.")]:
            ledger.group("granite-common-" + group + "-" + suffix, w, status, claim, refs)
    for row in prior:
        ledger.add("granite/pm/common/" + str(row["index"]), row["name"],
                   "granite-common-known-" + ("raw" if row["unit"] == "unverified" else "unit"))
    original = read("r7-x870e-b-rea")
    for index in sorted(new_indices):
        field = added["tracked_binary_fields"][str(index)]
        native = original["fields"][str(index)]
        label = next((native[key] for key in ("name", "label", "description") if key in native),
                     "Common word " + str(index))
        ledger.add("granite/pm/common/" + str(index), label,
                   "granite-common-r7-" + ("raw" if field["unit"] == "unverified" else "unit"))
    for suffix, status, claim in [
            ("unit", R, "Storage row, software producer/interpretation and stated software unit on exact "
             "one/two-target PM files. Each row is counted once across target/core replicas."),
            ("raw", P, "Capture layout and software dataflow exist. Independent engineering unit/event "
             "calibration is open. R7 computes three counter rates in raw counter/timer units.")]:
        ledger.group("granite-array-" + suffix, w, status, claim, [inv, *track(w, "c"),
                     "docs/amd-granite-counter-units.md", "docs/amd-granite-unit-calibration.md"])
    for kind in ("core", "target"):
        for row in inventory["pm_arrays"][kind + "_rows"]:
            ledger.add(f"granite/pm/{kind}/{row['row']}", row["name"],
                       "granite-array-" + ("raw" if row["unit"] == "unverified" else "unit"))
    groups = [
        ("x-reply", R, "Stored reply packing and selection in the supplied input files.", track(w, "a"),
         [("reply-pack", "RSMU reply packing"), ("cold-table-index", "MP5 cold calibration table/index rule")]),
        ("x-unknown", P, "A source/consumer boundary is known, but offline firmware work remains.",
         [inv, *track(w, "a"), *track(w, "d")],
         [("upstream-reply", "External producer of reply payload"), ("runtime-calibration", "Runtime calibration source and units"),
          ("mp5-commit", "Installed firmware and actual MP5 commit"), ("physical-core", "Physical CCD/core/OS binding")]),
        ("x-hob", R, "Bounded first matching descriptor, independent container/target projections and row "
         "comparison from the supplied files.", [*track(w, "b", 4), *track(w, "d")],
         [("core-status", "Core-status HOB list lookup"), ("apob", "APOB descriptor list lookup")]),
        ("x-shaper", R, "Captured stored curves/receiver contents and file-based comparison, independent "
         "of execution provenance.", [*track(w, "b", 5), *track(w, "a", 6)],
         [("host-local", "15-point host / saved/local comparison"), ("mp5-matrix", "15-point receiver comparison")]),
        ("x-boot", H, "The file-comparison result is complete. Establishing that these particular captures "
         "belong to one running physical machine/boot requires dated paired boot provenance.",
         [report("x870e-same-boot-audit"), *track(w, "d")],
         [("paired-boot", "Independent same-boot capture attribution")])]
    for key, status, claim, refs, items in groups:
        g = ledger.group(key, w, status, claim, refs)
        for ident, label in items:
            ledger.add("granite/" + ident, label, g)
    return {"common_word_count": inventory["pm_common"]["words"],
            "specific_software_fields_at_baseline": len(old_indices),
            "added_specific_fields": sorted(new_indices),
            "specific_software_fields_at_r7": len(old_indices | new_indices),
            "remaining_without_specific_decoder": sorted(set(range(inventory["pm_common"]["words"])) -
                                                       (old_indices | new_indices)),
            "reason_for_separate_denominator": "Raw copy/skip and slot layout are known for the fixed image. "
                "The remaining positions can include reserved/empty/aliased data. A raw word has no "
                "individually established product function simply by occupying storage.",
            "same_boot_verified": False, "mp5_commit_verified": False, "physical_core_binding_verified": False}


def extra_outcomes(ledger):
    g = ledger.group("wrx-mbec-software", "wrx90", R, "Fixed BIOS 1405 software state transitions on "
                     "ordinary traces in the modeled host/firmware boundary.", [*track("wrx90", "a", 4),
                     *track("wrx90", "a", 5), *track("wrx90", "a", 6), *track("wrx90", "a")])
    for ident, label in [("boot", "Startup/default selection"), ("queue", "Slot-5 queued request and limits"),
                         ("service", "Slot-5 service step"), ("latch", "Timer0 event latch on delivered interrupt")]:
        ledger.add("mbec-1405/" + ident, label, g)
    g = ledger.group("wrx-mbec-open", "wrx90", P, "Known bounded firmware slices; identifying normal "
                     "caller edges, the board net or the Timer0 clock chain requires additional offline "
                     "evidence as well as any physical observation.", track("wrx90", "a") + [report("r6-wrx90-sleigh")])
    for ident, label in [("callers", "Normal callers of B3FE/B7A0/D01D"),
                         ("selector", "Normal slot-5 caller of second-page selector 9D79"),
                         ("pin", "Package pin / board net / PWM or DAC conversion"),
                         ("timer", "Timer0 input clock, divider and elapsed service interval")]:
        ledger.add("mbec-1405/" + ident, label, g)
    for board in BOARDS:
        group = ledger.group(board + "-dmi", board, H, "The original routing predicate has been replayed "
                             "on concrete synthetic identities. Binding that predicate's observed path "
                             "to this physical system requires its actual DMI/device/cache-state capture.",
                             [report("r7-global-route-rea"), report("r7-global-route-sim"), "docs/hardware-acceptance.md"])
        ledger.add("physical/" + board + "/startup-route", "Actual board identity and startup route", group)
    physical = {
        "wrx90": ("Actual stable EC bank readback against original WRX90E dialog", track("wrx90", "b")),
        "w790": ("Actual near-nominal dual-clock readback against the original W790 panel", track("w790", "d")),
        "w890": ("Actual five EC rail replies and simultaneously displayed original labels", track("w890", "b")),
        "trx50": ("Actual named-board load-line readbacks and displayed two labels",
                  [report("r6-trx50-a-rea"), report("r3-trx50-full-refresh")]),
        "z790": ("Physical Z790 normal read-only channel report against its Linux original page", track("z790", "c")),
        "x870e": ("Actual unmodified 2503 / 98.84.0 PM snapshot against its native layout", track("x870e", "b"))}
    for board, (label, refs) in physical.items():
        g = ledger.group(board + "-capture", board, H, "The offline read-only comparison is implemented and "
                         "tested for the stated format. The remaining item is a corresponding observation "
                         "on the physical board. It neither certifies a live writer nor resolves other native gaps.",
                         ["docs/hardware-acceptance.md", *refs])
        ledger.add("physical/" + board + "/readback", label, g)

    for part, names, claim in [
            ("host", ["linux-module-version", "linux-token-first-read", "linux-port-caps-v1",
                      "host-bridge-identity", "adl-timing-reads", "default-tcc-target"],
             "Fixed module/source identity and supported parse or read projections."),
            ("bus", ["ec-rail-telemetry", "smbus-telemetry"], "Named telemetry profile result from bounded "
             "captured EC/SMBus inputs. Caller observations have individual evidence and source editions."),
            ("route", ["startup-menu", "menu-route"], "Original startup menu model and selected route output "
             "at their published boundary, including target/window order."),
            ("profiles", ["ccx-profile-session", "board-apply-notice", "intel-profile-picker", "intel-xoc-window"],
             "Selected logical profile editor, notice or window event projection. No credit for unmodeled "
             "OS dialog, durable file contents, or a different platform's hardware.")]:
        refs = {"host": ["ioctl", "registers"], "bus": ["ec", "smbus"],
                "route": ["init", "route"], "profiles": ["profiles", "dialogs"]}[part]
        g = ledger.group("shared-" + part, "shared", R, claim,
                         [report("r7-global-" + name + "-rea") for name in refs] +
                         [report("r7-global-" + part + "-sim"), "gui/core/r7_global_" + part + ".cpp"])
        for name in names:
            ledger.add("shared/" + name, name, g)
    older = [
        ("amd-umc", "AMD UMC offline capture decode", "docs/amd-umc-recovery.md", "docs/umc-offline-validation.md"),
        ("amd-pstates", "AMD PState read-only encoding", "docs/amd-pstates.md", "docs/amd-pstates-legacy-validation.md"),
        ("spd-base", "SPD base timing decode", "docs/spd-base-timings.md", "docs/spd-base-timings-validation.md"),
        ("spd-xmp4", "DDR4 XMP 2.0 decode", "docs/ddr4-xmp-recovery.md", "docs/ddr4-xmp-validation.md"),
        ("spd-xmp5", "DDR5 XMP 3.0 decode", "docs/ddr5-xmp-recovery.md", "docs/ddr5-xmp-validation.md"),
        ("spd-expo", "DDR5 EXPO 1.0 base profile decode", "docs/ddr5-expo-recovery.md", "docs/ddr5-expo-validation.md"),
        ("intel-hwp", "Intel HWP request fields", "docs/intel-hwp-requests.md", "docs/intel-hwp-requests-validation.md"),
        ("intel-vf", "Intel client V/F point read, supported contexts", "docs/intel-vf-recovery.md", "docs/intel-vf-validation.md"),
        ("intel-uncore", "Intel Ring/LLC range, documented model", "docs/intel-uncore-recovery.md", "docs/intel-uncore-validation.md"),
        ("amd-pm-native", "AMD native PM capture, exact layout", "docs/amd-pm-native.md", "docs/amd-pm-native-validation.md")]
    for ident, label, source, verification in older:
        g = ledger.group("shared-base-" + ident, "shared", R, "Previously validated public operation within "
                         "its stated input/model limits. No new board-level capability attributed.", [source, verification])
        ledger.add("shared/base/" + ident, label, g)


# Direct call sites in the fixed original ELF. These identify a distinct functional application
# panel behind each named menu item even where the port models its translated startup caption.
NATIVE_MENU_TARGETS = {
    "actionARC_Monitor": ("arc_pm0", 0x8e6aa0, 0x8e6abd, 0x730900),
    "actionCryo_Cooler": ("intel_cryo_cooler", 0x8e6d20, 0x8e6d3d, 0x836220),
    "actionDRAM_RGB": ("dimm_rgb", 0x8f0580, 0x8f0712, 0x7c5ff0),
    "actionForce_Sensor": ("PressureChartWidget", 0x8e7540, 0x8e755d, 0x4f2fc0),
    "actionSerial_Mon": ("serial_mon", 0x8e6b10, 0x8e6b2d, 0x9ab910),
    "actionWHEA_Monitor": ("whea_monitor", 0x8e6710, 0x8e672d, 0xa4db80),
}


def verify_original_calls(original_sha):
    with ZipFile(ROOT / "dist/octool-linux.zip") as archive:
        data = archive.read("octool-linux/octool")
    if hashlib.sha256(data).hexdigest() != original_sha:
        raise ValueError("Unexpected Linux original")
    # ELF64 e_shoff and e_shentsize/e_shnum. The only required sections are .symtab, its string
    # table, and the file-backed text section identified by each named STT_FUNC entry.
    section_start = struct.unpack_from("<Q", data, 40)[0]
    section_size, section_count = struct.unpack_from("<HH", data, 58)
    # ELF64_Shdr starts with name/type, four 64-bit fields, link/info, alignment/entry size.
    sections = [struct.unpack_from("<II4QII2Q", data, section_start + i * section_size)
                for i in range(section_count)]
    symbols = next(s for s in sections if s[1] == 2)
    strings = sections[symbols[6]]
    addresses = {value for _, handler, _, constructor in NATIVE_MENU_TARGETS.values()
                 for value in (handler, constructor)}
    names = defaultdict(list)
    for offset in range(symbols[4], symbols[4] + symbols[5], symbols[9]):
        name, info, _, section, address, size = struct.unpack_from("<IBBHQQ", data, offset)
        if address in addresses and info & 15 == 2 and section < len(sections):
            begin = strings[4] + name
            names[address].append((data[begin:data.index(b"\0", begin)].decode("ascii"), section, size))
    verified = {}
    for action, (panel, handler, call, constructor) in NATIVE_MENU_TARGETS.items():
        member = "on_" + action + "_triggered"
        entry = next(s for s in names[handler] if s[0] == f"_ZN10MainWindow{len(member)}{member}Ev")
        ctors = [n for n, _, _ in names[constructor] if n.startswith(f"_ZN{len(panel)}{panel}C1E")]
        if not ctors or not handler <= call < handler + entry[2]:
            raise ValueError((action, panel, handler))
        code = sections[entry[1]]
        call_bytes = data[code[4] + call - code[3]:code[4] + call - code[3] + 5]
        if call_bytes[0] != 0xe8 or call + 5 + struct.unpack("<i", call_bytes[1:])[0] != constructor:
            raise ValueError((action, "direct call"))
        verified[action] = {"panel": panel, "elf_menu_member": entry[0], "handler": hex(handler),
                            "size": entry[2], "call": hex(call), "bytes": call_bytes.hex(),
                            "constructor": hex(constructor), "constructor_symbol": ctors[0]}
    return verified


def menu_inventory(ledger, census):
    inventory = read("r7-global-init-rea")["editions"]
    table = {edition: value["initial_setup"]["actions"] for edition, value in inventory.items()}
    all_names = sorted(set().union(*(set(items) for items in table.values())))
    captions = {}
    attached = []
    for action in all_names:
        editions = {}
        for edition in table:
            if action in table[edition]:
                row = table[edition][action]
                editions[edition] = [row["text"], row["owners"]]
        captions[action] = editions
        if any(owners for _, owners in editions.values()):
            attached.append(action)
    targets = verify_original_calls(census["source_sha256"]["elf"])
    root_tabs = text("gui/main.cpp")
    routing = text("gui/core/r7_global_route.cpp")
    bound = set(re.findall(r'\{OriginalMenuAction::\w+, "(\w+)", "0x[\da-f]+", "0x[\da-f]+"', routing))
    if bound != set(read("r7-global-route-sim")["source"]["linux_elf"]["slots"]):
        raise ValueError("Route actions disagree with original-to-product comparison")
    g = ledger.group("shared-unported-panel", "shared", U, "The fixed Linux normal menu slot contains a direct "
                     "call to the named application panel constructor. Both editions inventory the panel. "
                     "The current product exposes only the startup menu label for this feature: it has no "
                     "panel body, specific command, route decoder, functional fixture or normal behavior "
                     "replay in the audited project. This concerns the feature body, not its known existence.",
                     [report("r7-global-init-rea"), report("r7-project-qt-census"), "gui/main.cpp",
                      "gui/core/r7_global_route.cpp", "gui/core/board_panel.cpp", "cli/commands.cpp"])
    class_names = {name for name, elf, pe in census["classes"] if elf is not None and pe is not None}
    for name, record in targets.items():
        if (name not in attached or record["panel"] not in class_names or name in bound
                or record["panel"].lower() in root_tabs.lower()):
            raise ValueError(("Revisit unported functional panel", name))
        ledger.add("shared/panel/" + name, captions[name]["elf"][0], g)

    # Only assign substantive investigation where the source or product covers an actual operation.
    # Other reachable discovery records remain unassessed, including entries with just a caption.
    evidence = {
        "AMDcpu": report("r7-global-profiles-rea"), "actionAMD_UMC": "docs/amd-umc-recovery.md",
        "actionRW_MSR": "docs/legacy-msr-failures.md", "actionRW_Memory": "docs/legacy-mmio-clients.md",
        "actionRW_PCI": "docs/gui-phase1.md", "actionRW_ECRAM": report("r7-wrx90-d-rea"),
        "actionIntel_Perf_Bais": "docs/intel-perfbias-research.md",
        "actionDDR5_SPD": "docs/ddr5-xmp-recovery.md", "actionVF_Points": report("r7-z790-d-rea"),
        "actionIntel_VF": report("r7-z790-inventory"), "actionVF_Curve": report("r7-z790-inventory"),
        "actionRW_OCMB": "docs/intel-oc-recovery.md",
        "actionECSMBUS": report("r7-global-ec-rea"), "actionPCH_SMBUS": report("r7-global-smbus-rea")}
    evidence.update({name: report("r7-global-route-rea") for name in bound})
    states = {}
    for name in attached:
        if name in targets:
            states[name] = ["untouched_feature_body", "see verified_original_calls"]
        elif name in evidence:
            states[name] = ["partial_or_related_function", evidence[name]]
        else:
            states[name] = ["inventory_only_unassessed", report("r7-global-init-rea")]
    return {"scope": "An attached QAction objectName in either original setup under the fixed corpus. "
            "Alternative titles share one ID. A conditional startup hide can follow attachment. The seven "
            "attached R7 route bindings resolve to different endpoints or frontiers. This is a menu-level "
            "index, not a count of complete panels or of hardware capabilities.",
            "edition_columns": ["original_text", "parent_menus"],
            "constructed": {edition: len(tab) for edition, tab in table.items()},
            "attached": {edition: sum(bool(v["owners"]) for v in tab.values()) for edition, tab in table.items()},
            "constructed_union": len(all_names), "attached_union": len(attached),
            "never_attached_in_captured_setups": sorted(set(all_names) - set(attached)),
            "registered_r7_menu_action_names": sorted(bound), "attached_with_r7_route_binding": sorted(bound & set(attached)),
            "feature_body_assessment_counts": dict(sorted(Counter(s[0] for s in states.values()).items())),
            "feature_body_assessment": states, "verified_original_calls": targets, "actions": captions}


def registered_surfaces():
    board_path = "gui/core/board_panel.cpp"
    board_code = text(board_path)
    table = defaultdict(dict)
    for board, action, editable, decoder in re.findall(
            r'\{"(\w+)", "([\w-]+)", (true|false), (\w+)\}', board_code):
        if action in table[board]:
            raise ValueError((board, action))
        table[board][action] = [editable == "true", decoder]
    if not all(table.values()):
        raise ValueError("Empty action registry")
    # Legacy branches are explicit in the source; typed-call preconditions are not additional actions.
    branches = {
        "w790": (("faon-ehv-ocp-apply faon-ehv-ocp-refresh rails-apply faon-ehv-combined-apply "
                  "vcore-fivra-ocp-apply vcore-fivra-ocp-refresh", board_path),
                 ("faon-ehv-loadline-apply clocks-refresh loadline-refresh faon-ehv-loadline-refresh "
                  "rails-refresh", "gui/core/board_w790.cpp")),
        "w890": (("vrm-address-probe", board_path), ("vrm-mc-refresh vrm-refresh vrm-dual-refresh "
                  "vrm-ehv-refresh rails-refresh", "gui/core/board_w890.cpp")),
        "named_tr5": (("constructor-probes clocks-init-refresh mb2-bclk-refresh", board_path),
                      ("full-refresh first-apply clocks-refresh vcore0-refresh enable-refresh",
                       "gui/core/board_tr5.cpp"), ("loadline-refresh loadline-apply", "gui/core/tr5_loadline.cpp"))}
    legacy = defaultdict(dict)
    for key, rules in branches.items():
        for names, path in rules:
            source = text(path)
            for name in names.split():
                if '"' + name + '"' not in source:
                    raise ValueError((path, name))
                for board in (("wrx90e", "trx50") if key == "named_tr5" else (key,)):
                    legacy[board][name] = path
    fixtures = defaultdict(lambda: defaultdict(list))
    for path in sorted((ROOT / "analysis/fixtures").glob("*.json")):
        # Only schema-1 board captures can witness a board registration. Other protocols have their own APIs.
        obj = json.loads(path.read_text(encoding="utf-8-sig"))
        if isinstance(obj, dict) and obj.get("schema") == 1 and all(k in obj for k in ("board", "action", "inputs")):
            fixtures[obj["board"]][obj["action"]].append(path.name)
    surfaces = {}
    for board in sorted(set(table) | set(legacy) | set(fixtures)):
        actions = sorted(table[board].keys() | legacy[board].keys())
        if not set(fixtures[board]).issubset(actions):
            raise ValueError((board, "fixture without decoder", sorted(set(fixtures[board]) - set(actions))))
        surfaces[board] = {"total": len(actions), "explicit_registry": dict(sorted(table[board].items())),
                           "legacy_dispatch": dict(sorted(legacy[board].items())),
                           "bundled_fixture_per_action": {a: fixtures[board].get(a, [None])[0] for a in actions}}
    parser = text("cli/commands.cpp").split("Command parse(", 1)[1].split("std::set<std::string> keys", 1)[0]
    cli = sorted(set(re.findall(r'"([a-z][a-z0-9-]+)"', parser)))
    return {"scope": "Registered executable entry points. Shared TR5 board labels can reach the same decoder. "
            "A bundled fixture name records availability; it is not credited as a fresh execution.",
            "board_registry": board_path, "by_capture_board_id": surfaces,
            "registered_board_action_pairs": sum(s["total"] for s in surfaces.values()),
            "unique_action_names": len({a for s in surfaces.values() for a in s["bundled_fixture_per_action"]}),
            "cli_command_count": len(cli), "cli_commands": cli,
            "other_file_protocols": {"intel-memory-decode": "gui/core/intel_memory.cpp",
                                     "amd-pm-decode": "gui/core/amd_pm.cpp",
                                     "amd-core-status-decode": "gui/core/amd_granite_core_status.cpp",
                                     "amd-topology-decode": "cli/commands.cpp",
                                     "amd-curve-shaper-preview": "cli/commands.cpp"}}


def fixture_replay(registrations, executable):
    by_board = registrations["by_capture_board_id"]
    corpus = []
    fixtures = {}
    for path in sorted((ROOT / "analysis/fixtures").glob("*.json")):
        obj = json.loads(path.read_text(encoding="utf-8-sig"))
        if isinstance(obj, dict) and obj.get("schema") == 1 and all(k in obj for k in ("board", "action", "inputs")):
            fixtures[path.name] = obj
            corpus.append((path.name, "bundled", obj))
    templates = {"manual-bclk-refresh": "board-tr5-manual-bclk.json",
                 "loadline-refresh": "board-trx50-loadline-apply.json",
                 "faon-ehv-ocp-refresh": "board-w790-faon-ehv-ocp-apply.json",
                 "vcore-fivra-ocp-refresh": "board-w790-vcore-fivra-ocp-windows.json",
                 "clocks-refresh": "board-wrx90e-clocks-refresh.json"}
    dmi = {"trx50": "Pro WS TRX50-SAGE WIFI", "wrx90e": "Pro WS WRX90E-SAGE SE"}
    for board, reg in by_board.items():
        for action, existing in reg["bundled_fixture_per_action"].items():
            if existing:
                continue
            shared = None
            if board in dmi:
                other = "trx50" if board == "wrx90e" else "wrx90e"
                shared = by_board[other]["bundled_fixture_per_action"].get(action)
            source = shared or templates[action]
            obj = deepcopy(fixtures[source])
            obj.update(board=board, action=action)
            if board in dmi:
                obj["dmi_product"] = dmi[board]
            if board == "w790":
                obj.pop("dmi_product", None)
                obj.update(pci_vendor=0x8086, gnr_sp=False)
            if not shared and action.endswith("-refresh"):
                if action != "manual-bclk-refresh":
                    obj["inputs"].pop("edits", None)
                obj["inputs"].pop("refresh_after_apply", None)
            corpus.append((source, "derived", obj))

    def canonical(value):
        return json.dumps(value, ensure_ascii=True, separators=(",", ":"), sort_keys=True)

    payload = "".join(canonical(obj) + "\n" for _, _, obj in corpus).encode()
    expected_errors = {"board-w890-ehv-ec-short.json": -22}
    accepted = {(obj["board"], obj["action"]) for name, kind, obj in corpus
                if kind != "bundled" or name not in expected_errors}
    expected_pairs = {(board, action) for board, regs in by_board.items()
                      for action in regs["bundled_fixture_per_action"]}
    if accepted != expected_pairs:
        raise ValueError(("Missing accepted fixture", sorted(expected_pairs - accepted)))
    expected_digest = "39f2fe1feda7c4560b601036007cf606666c68cbd7804e3ba24fe54796ef92db"
    expected_fields = 4319
    if executable is not None:
        run = subprocess.run([str(executable.resolve())], input=payload, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, check=True, timeout=120)
        rows = [json.loads(line) for line in run.stdout.splitlines()]
        if len(rows) != len(corpus):
            raise ValueError("Incomplete public probe output")
        accepted_outputs = []
        for (name, kind, obj), output in zip(corpus, rows):
            expected = expected_errors.get(name, 0) if kind == "bundled" else 0
            if output["error"] != expected or (expected == 0) != bool(output["fields"]):
                raise ValueError(("Unexpected public decode result", name, obj["board"], obj["action"], output))
            if expected == 0:
                record_hash = hashlib.sha256(canonical(output).encode()).hexdigest()
                accepted_outputs.append([obj["board"] + "." + obj["action"], name, kind, len(output["fields"]),
                                         output["error"], record_hash])
        digest = hashlib.sha256(canonical(accepted_outputs).encode()).hexdigest()
        field_count = sum(row[3] for row in accepted_outputs)
        if (digest, field_count) != (expected_digest, expected_fields):
            raise ValueError(("Different public projection", digest, field_count))
    return {"probe_source": "analysis/tools/r6-workstation-boundary-probe.cpp",
            "probe_interface": "One JSON request per line to decodeBoardPanelCapture; the probe emits the "
                "public error, panel, fields, labels and edit controls. No GUI, driver, original executable "
                "or physical transaction is run by this check.",
            "total_calls": len(corpus), "unchanged_bundled_files": len(fixtures),
            "derived_normal_readback_or_shared_board_inputs": len(corpus) - len(fixtures),
            "accepted": len(corpus) - len(expected_errors), "expected_rejections": expected_errors,
            "accepted_distinct_board_action_pairs": len(accepted),
            "accepted_pairs_by_board": dict(sorted(Counter(board for board, _ in accepted).items())),
            "accepted_output_field_records": expected_fields, "normalized_input_sha256": hashlib.sha256(payload).hexdigest(),
            "normalized_accepted_public_projections_sha256": expected_digest,
            "core_archives_in_paired_run_sha256": {
                "msvc": "b5bac0fc48b34fb534228cd448016ca5abeb4de767f2db0300280563dcf73221",
                "clang": "fb3fbbaeef1eeddbd99428ccaef03019e1d73643251ee09e3b4df045956531c8"},
            "paired_run_product_and_fixture_fingerprint": PRODUCT_FINGERPRINT,
            "regression_sources": [report("r7-msvc-regression"), report("r7-clang-regression")],
            "reproduction": "Build the checked-in probe and cli/json.cpp against the R7 product core with "
                "gui/core and cli include paths. Add --product-probe PATH to --check to verify actual "
                "output equality. Plain --check rebuilds the corpus and static ledger.",
            "scope": "These are software ingress checks. A successful ordinary fixture may legitimately "
                "display a captured pending or short read. Several board/action names share one backend. "
                "Original behavioral equivalence is supported separately by each semantic item's evidence."}


def native_functions(inventories, menus):
    """Class-qualified native entry points have a separate denominator from controls/fields."""
    entries = {}

    def add(key, boards, addresses, status, reason, evidence):
        row = entries.setdefault(key, {"boards": [], "entry": {}, "status": status,
                                       "scope": reason, "evidence": []})
        if row["status"] != status:
            raise ValueError(("Conflicting semantic assessment", key))
        row["boards"] = sorted(set(row["boards"]) | set(boards.split()))
        row["evidence"] = sorted(set(row["evidence"]) | set(evidence))
        for edition, address in addresses.items():
            if address and edition in row["entry"] and address != row["entry"][edition]:
                raise ValueError((key, edition, address, row["entry"][edition]))
            if address:
                row["entry"][edition] = address

    for board in ("wrx90", "w790", "w890", "trx50", "z790"):
        inv = inventories[board]
        source = report("r7-" + board + "-inventory")
        members = []
        if board == "z790":
            for panel, routes in inv["selected_method_routes"].items():
                for row in routes:
                    members.append((panel, row["method"], {"elf": row.get("elf_callback_symbol_rva"),
                                                          "windows": row.get("pe_callback_rva")}))
        else:
            for panel, original in inv["panels"].items():
                for edition in ("elf", "windows"):
                    other = "elf" if edition == "elf" else "pe"
                    if board == "wrx90":
                        rows = [(r["method"], r["target_rva"]) for r in original["meta_objects"][other]["slots"]]
                    elif board == "w790":
                        rows = [(r["slot"], r["target_rva"]) for r in original["metaobject_dispatch"][edition]["methods"]]
                    elif board == "w890":
                        rows = [(r["method"], r[other]["body_rva"]) for r in original["methods"]]
                    else:
                        rows = [(r["name"], r["rva"]) for r in original["original"][other]["qt_meta"]["methods"]]
                    for name, address in rows:
                        members.append((panel, name, {edition: address}))
        for panel, name, addresses in members:
            status = P
            rationale = "Measured originating class and dispatch. Whole ordinary native behavior in both " \
                        "applicable editions lacks end-to-end product evidence."
            refs = [source]
            if panel in ("w790_vrm_module", "w890_vrm_module") and name.startswith("on_pushButton"):
                status = R
                rationale = "The selected independent VRM Apply slot has a measured normal row operation " \
                            "and captured product feedback. Physical acceptance is separate."
                refs += track(board, "a", 6) if board == "w790" else track(board, "b", 6) + track(board, "a", 5)
            elif (panel, name) == ("w790_mb", "on_pushButton_7_clicked"):
                status = R
                rationale = "Normal bounded near-100 MHz two-clock click and explicit separate readback."
                refs += track("w790", "d")
            elif (panel, name) == ("tr5_mb", "on_pushButton_2_clicked"):
                status = R
                rationale = "Normal fallback eight-editor feedback on both editions."
                refs += track("trx50", "c")
            elif (panel, name) == ("tr5_mb", "on_pushButton_7_clicked"):
                status = R
                rationale = "Fallback normal manual-clock click and independent display refresh."
                refs += track("trx50", "a", 5)
            elif (panel, name) == ("tr5_mb2", "on_pushButton_7_clicked"):
                status = R
                rationale = "Windows registered clock click. Linux does not register this slot in the form."
                refs += track("wrx90", "b", 6)
            elif (panel, name) == ("intel_ctl", "on_domain_2_currentIndexChanged"):
                rationale = "All normal visibility outcomes are known. Public Write capture mapping is partial."
                refs += track("z790", "b")
            elif (panel, name) == ("MainWindow", "on_actionVF_Points_triggered"):
                status = R
                rationale = "Normal recorded client menu invocation, both point lists and publication."
                refs += track("z790", "d")
            elif panel == "rw_ecram" and name == "refreshit":
                rationale = "Complete/pending grid publication is recovered. Writer/worker interleavings " \
                            "within the PE GUI consumption loop remain open."
                refs += track("wrx90", "b")
            add(panel + "::" + name, board, addresses, status, rationale, refs)

    for panel, content in inventories["trx50"]["panels"].items():
        addr = {ed: content["original"][key]["entries"]["constructor"]["function"]["rva"]
                for ed, key in (("elf", "elf"), ("windows", "pe"))}
        add(panel + "::" + panel, "trx50 wrx90" if panel == "tr5_mb2" else "trx50", addr, P,
            "Both constructor routes studied; modeled probes, topology/visibility and startup display "
            "cover selected paths.", [report("r7-trx50-inventory"), *track("trx50", "a", 4)])
    for row in inventories["trx50"]["menu"]["fallback_shown_windows"]:
        name = row["window"]
        add(name + "::" + name, "trx50", {"elf": row["elf_target"], "windows": row["pe_target"]}, U,
            "Construction/show is witnessed at the caller. Companion tuner behavior has no functional "
            "product implementation in the audited scope.", [report("r7-trx50-inventory"),
                                                              "docs/legacy-qt-callbacks.md",
                                                              "gui/core/r7_global_route.cpp"])
    for name, key in (("timings_adl", "MMIO formatter"), ("timings_adl3", "ADL Times formatter")):
        cls = "intel_memtime" if name == "timings_adl" else "intel_adl_memtime"
        add(cls + "::" + name, "z790", {"elf": inventories["z790"]["source_windows"]["elf"][key]["rva"]},
            P, "Published Linux rows have measured functional projections. Unresolved rows or Windows parity "
            "remain separate.", [report("r7-z790-inventory"), *track("z790", "a"), *track("z790", "c")])
    vf = read("r7-z790-d-rea")["editions"]
    for kind, label in (("core_enum", "check_vfpt"), ("ring_enum", "check_vfpt_ring")):
        addresses = {edition: vf[ed]["spans"][kind]["rva"] for edition, ed in (("elf", "elf"), ("windows", "pe"))}
        add(label, "z790", addresses, R, "Original ordinary successful enumeration on the supported client "
            "branch, with product point list comparison.", track("z790", "d"))

    x_functions = ["is_granite", "AMD_PM_LOG::get_layout", "AMD_PM_LOG::get_percore_power_offset",
                   "AMD_PM_LOG::get_pm_patch", "MainWindow::on_actionVRM_triggered"]
    symbols = inventories["x870e"]["original_application"]["linux_symbols"]
    if len(x_functions) != len(symbols):
        raise ValueError("X870E symbol inventory changed")
    for label, row in zip(x_functions, symbols):
        if label.split("::")[-1] not in row["symbol"]:
            raise ValueError((label, row))
        add(label, "x870e", {"elf": row["rva"]}, P, "Original application anchor. Exact-version PM decoders "
            "and a VRM route exist; full original panel/report behavior is open.", [report("r7-x870e-inventory")])
    for row in read("r7-x870e-a-rea")["routes"]:
        add(row["source"] + "/selector/" + row["selector"], "x870e", {row["source"]: row["entry"]}, P,
            "Original dispatch entry for a measured reply/calibration route. External input producer "
            "or runtime calibration remains open.", track("x870e", "a"))
    # The source reports distinguish functions from instruction windows inside these functions.
    # Count PEI/DXE lookups separately, since they belong to different fixed modules.
    for src, rva in [("pei_consumer", "0x1f7b"), *[(item["role"], item["selector_rva"]) for item
                         in inventories["x870e"]["hob_and_apob"]["provider_windows"]]]:
        image = src if src == "pei_consumer" else "dxe_" + src
        add(image + "/lookup", "x870e", {image: rva}, P,
            "Measured first-match prefix/order. Downstream external pointer use, installed provider "
            "and physical identity do not have full evidence.", track("x870e", "d"))
    for label, address, status, description, refs in [
            ("PM metadata", "0x2d1a0", R, "The complete ordinary PM version/length result for both supported "
             "widths was recovered from this entry and is consumed by the exact-version PM decoder.",
             [report("r7-x870e-inventory"), "docs/amd-granite-pm.md", "gui/core/amd_pm.cpp"]),
            ("saved Shaper getter", "0x2ac14", R, "The normal five packed saved-table words for RSMU "
             "selector 0x84 match the documented read operation; they do not determine physical commit.",
             ["docs/amd-granite-curve-shaper.md", "docs/amd-granite-shaper-write.md"]),
            ("array export", "0x2f54c", P, "Per-target original scatter and file offsets are established. "
             "The exporter and producer paths do not give eight independent engineering units.",
             [report("r7-x870e-inventory"), *track("x870e", "c")])]:
        image = "mp5" if label == "array export" else "smu"
        add(image + "/" + label, "x870e", {image: address}, status, description, refs)
    for name, addr, status, meaning in (
            ("normal queued slot-5 setter", "0xa722", R, "Normal host-page/scheduler requests, limits "
             "and resulting queued software state."),
            ("slot service", "0x2033", R, "Original bounded movement of the active word toward the queued "
             "target in an independently delivered ordinary service event."),
            ("Timer0 ISR", "0xdae6", R, "Register reload and event latch for a delivered interrupt. "
             "Elapsed board time is a separate unresolved question."),
            ("Timer0 setup", "0xd154", P, "Mode and reload are known. Physical oscillator/divider timing "
             "and the board service interval remain unverified."),
            ("direct decrement", "0xb3fe", P, "Direct body executes, but its ordinary incoming caller "
             "is not established."),
            ("direct increment", "0xb7a0", P, "Direct body executes, but its ordinary incoming caller "
             "is not established."),
            ("Timer0 borrower", "0xd01d", P, "Direct borrow/restore is measured. Normal call provenance "
             "and physical elapsed time remain open.")):
        add("mbec1405/" + name, "wrx90", {"mbec_common_code": addr}, status, meaning,
            [*track("wrx90", "a", 5), *track("wrx90", "a", 6), *track("wrx90", "a")])
    bindings = read("r7-global-route-sim")["source"]
    memberships = {"actionW790_MB": "w790 w890", "actionAM5_MB_2": "wrx90 trx50 x870e",
                   "actionADL_MB": "z790", "actionMemory_Timings": "z790 w790 w890",
                   "actionControls": "z790 w790 w890", "actionVRM": "wrx90 w790 w890 trx50 z790 x870e",
                   "actionAMD_Monitor": "wrx90 trx50 x870e", "actionAMD_Vermeer_PM": "shared"}
    for action, boards in memberships.items():
        add("MainWindow::on_" + action + "_triggered", boards, {
                "elf": bindings["linux_elf"]["slots"][action], "windows": bindings["windows_pe"]["slots"][action]},
            P, "Selected routing branches or prefix have product evidence. The launched panels and all "
            "reachable configurations are not collectively certified.", [report("r7-global-route-rea"),
                                                                        report("r7-global-route-sim")])
    profiles = read("r7-global-profiles-rea")["source_artifacts"]
    for op in ("save", "load"):
        add("cpufunctions::on_" + op + "_profile_clicked", "shared", {"elf": profiles["elf"]["coordinates"][op]["rva"],
                                                 "windows": profiles["pe"]["coordinates"][op]["rva"]}, R,
            "Ordinary 16-field virtual-file operation for the documented input. Real chooser/durable storage "
            "behavior is outside this contract.", [report("r7-global-profiles-rea"), report("r7-global-profiles-sim")])
    host = read("r7-global-host-sim")["sources"]["application"]
    for name, label in (("identity", "ADL host-bridge predicate"), ("thermal", "default TCC getter")):
        add(label, "shared", {e: host[e][name] for e in ("elf", "windows")}, R,
            "Both fixed original implementations' normalized predicate/temperature output from the "
            "supported, finite captured reads.", [report("r7-global-registers-rea"), report("r7-global-host-sim")])
    add("intel_memtime::timings_adl", "z790", {"windows": host["windows"]["timing_report"]}, P,
        "Captured Windows timing-read slice.", [report("r7-global-registers-rea")])
    bus = read("r7-global-bus-sim")["originals"]
    for name in ("Rd_ECSMB_Byte", "Rd_ECSMB_Word", "Rd_ECSMB_Block", "comby::get_16bit"):
        add(name, "w790 w890 shared", {e: bus[e][name] for e in ("elf", "windows")}, P,
            "Named EC/SMBus receipt profiles have a verified product output. Protocol behavior outside "
            "the selected profile remains open.", [report("r7-global-ec-rea"), report("r7-global-smbus-rea"),
                                                   report("r7-global-bus-sim")])
    for action, row in menus["verified_original_calls"].items():
        name = row["panel"]
        add(name + "::" + name, "shared", {"elf": row["constructor"]}, U,
            "Verified original constructor target. Only the original menu listing is represented by the "
            "port for this feature.", [report("r7-global-init-rea"), "gui/main.cpp",
                                       "gui/core/r7_global_route.cpp", "cli/commands.cpp"])
    all_keys = {image for row in entries.values() for image in row["entry"]}
    return {"unit": "One original named callable/class method, or one fixed firmware dispatch/lookup "
            "entry with a concrete body address. Shared board usage and both editions coalesce by identity. "
            "An address can serve several distinct Qt members. An unresolved indirect PE slot keeps "
            "its ELF identity. Complete normal output in a specified context is the credit threshold. "
            "A dispatcher hit or anchored first instruction alone earns no recovered credit.",
            "bounds": "All class-local Qt methods from the seven inventoried physical board forms, four "
            "Z790 panel classes plus five selected MainWindow slots, and the named extra application and "
            "firmware entries listed below. Unenumerated indirect calls, other original classes and firmware "
            "procedures have no inferred status.",
            "by_board": {board: counts(row["status"] for row in entries.values() if board in row["boards"])
                         for board in (*BOARDS, "shared")},
            "unique": counts(row["status"] for row in entries.values()),
            "unique_entry_addresses_per_image": {image: len({row["entry"][image] for row in entries.values()
                                                             if image in row["entry"]}) for image in sorted(all_keys)},
            "entries": dict(sorted(entries.items()))}


def native_reachability(functions, census):
    old = read("legacy-qt-callbacks-windows")
    if old["source_elf_sha256"] != census["source_sha256"]["elf"] or old["metadata_mismatches"]:
        raise ValueError("Unexpected callback mapping reference")
    mapped = {}
    for cls in old["classes"]:
        for m in cls["methods"]:
            if not m["metadata_target_match"] or m["outcome"] != "callback-boundary":
                raise ValueError((cls["class"], m["method_index"]))
            addr = hex(m["target"])
            key = cls["class"] + "::" + m["metadata_method"]
            if key in mapped:
                raise ValueError("Duplicate callback identity: " + key)
            mapped[key] = addr
    selected = functions["entries"]
    overlap = set(mapped) & set(selected)
    for name in overlap:
        if selected[name]["entry"].get("elf") != mapped[name]:
            raise ValueError(("Conflicting original callback coordinates", name))
    older_addr = set(mapped.values())
    selected_addr = {v["entry"]["elf"] for v in selected.values() if "elf" in v["entry"]}
    return {"evidence": [report("legacy-qt-callbacks-windows"), "analysis/fixtures/legacy-qt-callbacks.json",
                         "docs/legacy-qt-callbacks.md"],
            "scope": "The earlier Windows-hosted emulator ran original Linux ELF metacalls on synthetic "
            "objects and reached each callback entry. These results identify entry reachability under "
            "the supplied Qt invocation; they do not prove a normal menu can trigger every callback. The "
            "scored callable inventory adds application functions, firmware and direct-only evidence. "
            "No complete normal entry-to-leaf native call graph exists for either original.",
            "previous_qt_classes": len(old["classes"]), "previous_qt_method_indices": len(mapped),
            "previous_distinct_elf_targets": len(older_addr),
            "previous_method_names_present_in_scored_inventory": len(overlap),
            "scored_logical_callables": len(selected),
            "union_named_callables_in_these_two_indexes": len(mapped.keys() | selected.keys()),
            "previous_methods_outside_scored_body_inventory": len(mapped.keys() - selected.keys()),
            "union_distinct_elf_target_and_selected_entry_addresses": len(older_addr | selected_addr),
            "previous_original_methods_by_class": {c["class"]: c["method_count"] for c in old["classes"]}}


def coverage(executable=None):
    original = read("r7-project-qt-census")
    inventories = {name: read("r7-" + name + "-inventory") for name in BOARDS}
    controls = forms(inventories)
    ledger = Ledger()
    intel_board_controls(ledger, inventories, controls)
    tr5_controls(ledger, inventories, controls)
    z790_outcomes(ledger, inventories["z790"])
    x = x870e_outcomes(ledger, inventories["x870e"])
    extra_outcomes(ledger)
    menus = menu_inventory(ledger, original)
    functions = native_functions(inventories, menus)
    product = registered_surfaces()
    for row in functions["entries"].values():
        for path in row["evidence"]:
            if not (ROOT / path).is_file():
                raise FileNotFoundError(path)
    framework_examples = ("QAction", "QObject", "QApplication", "QLineEdit", "QWidget",
                          "QComboBox", "QTimer", "QThread", "QAbstractItemModel", "QDialog")
    classes = {row[0]: row[1:] for row in original["classes"]}
    return {"schema": "octool.r7.measured-coverage.v1",
            "baseline": "ef0846966ca380b03d87546c1da618b506dde429",
            "implementation": IMPLEMENTATION, "implementation_tree": "b28d817de4148e47b729b7d19af1f75c430bd71d",
            "states": {"recovered": "The stated ordinary software output/operation has original evidence "
                        "and a corresponding verified product outcome for the specified inputs/edition.",
                       "hardware_only": "A narrowly named observation on the actual board is the only missing "
                        "evidence for this item. This does not certify other firmware, drivers or live writers.",
                       "partial": "Some source or product behavior is known, with a remaining offline "
                        "implementation, semantic, edition, timing or firmware question.",
                       "untouched": "Original feature body exists and the audited product and behavioral "
                        "reports do not implement or exercise it. Names, routing or constructor identification "
                        "are recorded separately."},
            "scope": "Semantic item IDs denote one particular original control, field ordinal, selector, "
                     "operation, or explicitly bounded remaining observation. Denominator is the union of "
                     "the items below, not native instructions, working machines, all firmware functions, "
                     "or total engineering effort. Per-board rows overlap on original shared controls. "
                     "The global callable, menu, registration and physical-sampling denominators are independent.",
            "source_sha256": original["source_sha256"], "hardware_runs": 0,
            "source_reports": [report("r7-project-qt-census"), report("r7-global-init-rea"),
                               *[report("r7-" + board + "-inventory") for board in BOARDS]],
            "prior_end_to_end_product_evidence": [report("r1-r4-closeout"), report("r5-regression"),
                                                  report("r5-cli"), report("r6-regression"), report("r6-cli")],
            "whole_original_census": {"original_report": report("r7-project-qt-census"),
                "by_edition": original["counts"], "union_class_names": original["union_class_names"],
                "class_names_in_both_editions": original["class_names_in_both_editions"],
                "native_inventory": original["native_inventory"],
                "verified_external_framework_examples": {name: classes[name] for name in framework_examples},
                "classification": "Qt/framework types, workers and application forms share the metadata tables. "
                    "No application eligibility rule is inferred from a class-name prefix. Broad ELF symbols "
                    "and Windows unwind fragments have no complete product-reachable call graph."},
            "original_controls": {"unit": "One original directly editable/activatable QLineEdit, QComboBox, "
                "QCheckBox or QPushButton in an inventoried form. Caption, layout, read-only label and form "
                "objects do not count. Z790 selector/row and X870E firmware denominators are elsewhere.",
                "unique": sum(len(v["objects"]) for v in controls.values()), "by_class": controls,
                "memberships": {b: sum(len(v["objects"]) for v in controls.values() if b in v["boards"])
                                for b in ("wrx90", "w790", "w890", "trx50")}},
            "semantic_items": ledger.summary(), "original_functions": functions,
            "known_native_reachability": native_reachability(functions, original), "main_menu": menus,
            "product_entry_points": product, "verified_public_captures": fixture_replay(product, executable),
            "granite_common_words": x}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--check", action="store_true")
    mode.add_argument("--output", type=Path)
    parser.add_argument("--product-probe", type=Path, help="compare actual public decoder output with the frozen result")
    args = parser.parse_args()
    result = coverage(args.product_probe)
    output = json.dumps(result, ensure_ascii=False, indent=2) + "\n"
    if args.check:
        if REPORT.read_text(encoding="utf-8") != output:
            raise SystemExit("R7 coverage differs from " + str(REPORT))
    else:
        args.output.write_bytes(output.encode("utf-8"))
    print("Semantic outcomes:", result["semantic_items"]["unique"])
    print("Original functions:", result["original_functions"]["unique"])
    print("Attached QAction names:", result["main_menu"]["attached_union"])
    if args.product_probe:
        print("Verified public captures:", result["verified_public_captures"]["total_calls"])


if __name__ == "__main__":
    main()

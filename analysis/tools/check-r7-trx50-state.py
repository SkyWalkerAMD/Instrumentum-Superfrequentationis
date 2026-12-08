#!/usr/bin/env python3
"""Compare the public TR5 capture and edit interfaces to fixed window observations.

Link r7-trx50-state-probe.cpp and cli/json.cpp with octool_core, including cli/
and gui/core/. Use --probe PATH and --output FILE, or --check FILE to verify a
saved report. All generated inputs go only to the converter under test.
"""
import argparse
from collections import Counter, defaultdict
from copy import deepcopy
from dataclasses import dataclass
import hashlib
from itertools import product
import json
from pathlib import Path
import struct
import subprocess
from zipfile import ZipFile


ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "analysis/fixtures"
VALIDATION = ROOT / "docs/validation"


def compact(value):
    return json.dumps(value, ensure_ascii=True, separators=(",", ":"), sort_keys=True)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def fixture(name):
    return json.loads((FIXTURES / (name + ".json")).read_bytes())


def truth(value):
    return "true" if value else "false"


def display(value):
    return truth(value) if isinstance(value, bool) else str(value)


def read_oracles(linux_zip, windows_pe):
    paths = {k: VALIDATION / f"r7-trx50-{k}-rea.json" for k in "abcd"}
    oracle = {k: json.loads(p.read_bytes()) for k, p in paths.items()}
    with ZipFile(linux_zip) as archive:
        elf = archive.read("octool-linux/octool")
    pe = windows_pe.read_bytes()
    modules = {"elf": sha(elf), "pe": sha(pe)}
    c = oracle["c"]["editions"]
    d = oracle["d"]["sources"]
    if (modules["elf"] != oracle["a"]["source"]["sha256"] or
            modules["elf"] != oracle["b"]["source"]["sha256"] or
            any(modules[k] != c[k]["source_sha256"] or modules[k] != d[k + "_sha256"] for k in modules)):
        raise ValueError("Original image identity differs from the source observations")
    segments = []
    start, = struct.unpack_from("<Q", elf, 32)
    width, count = struct.unpack_from("<HH", elf, 54)
    for i in range(count):
        kind, _, offset, addr, _, size = struct.unpack_from("<IIQQQQ", elf, start + width * i)
        if kind == 1:
            segments.append((addr, size, offset))
    pe_pos, = struct.unpack_from("<I", pe, 60)
    section_count, = struct.unpack_from("<H", pe, pe_pos + 6)
    optional_size, = struct.unpack_from("<H", pe, pe_pos + 20)
    sections = []
    for i in range(section_count):
        pos = pe_pos + 24 + optional_size + 40 * i
        addr, size, offset = struct.unpack_from("<III", pe, pos + 12)
        sections.append((addr, size, offset))
    anchors = {}
    first = next(r for r in oracle["b"]["source"]["functions"] if r["symbol"] == "tr5_mb::on_pushButton_clicked")
    spans = [("elf", "fallback_first_apply", first), ("elf", "fallback_refresh", c["elf"]["spans"]["refresh"]),
             ("elf", "fallback_second_apply", c["elf"]["spans"]["second_apply"]),
             ("pe", "fallback_second_apply", c["pe"]["spans"]["second_apply"]),
             ("pe", "fallback_refresh", c["pe"]["spans"]["refresh"]),
             ("pe", "named_refresh", d["spans"]["pe_refresh"]),
             ("pe", "named_publication", d["spans"]["pe_publication_through_return"]),
             ("elf", "named_refresh", d["spans"]["elf_refresh"])]
    for edition, label, span in spans:
        address, length = int(span["rva"], 16), span["size"]
        mappings, blob = (segments, elf) if edition == "elf" else (sections, pe)
        offsets = [offset + address - start for start, size, offset in mappings
                   if start <= address and address + length <= start + size]
        if len(offsets) != 1 or sha(blob[offsets[0]:offsets[0] + length]) != span["sha256"]:
            raise ValueError(f"Source window differs at {edition} {label}")
        anchors[edition + "/" + label] = {key: span[key] for key in ("rva", "size", "sha256")}
    return oracle, {"image_sha256": modules, "hashed_original_windows": anchors,
                    "report_sha256": {p.name: sha(p.read_bytes()) for p in paths.values()}}


@dataclass
class Case:
    group: str
    name: str
    text: str
    edits: object
    expect: dict
    observations: tuple


def case(group, name, cap, want, *, edits=None, observations=(), reject=False, text=None):
    expected = {"accepted": not reject}
    if reject:
        expected.update({"field_order": [], "edit_order": [], "enable": -1, "tmc": [False, 0, False, 0]})
    else:
        expected.update({"board": cap["board"], "action": cap["action"],
                         "panel": "tr5_mb" if cap["board"] == "tr5" else "tr5_mb2"})
    expected.update(want)
    return Case(group, name, compact(cap) if text is None else text, edits, expected, tuple(observations))


def rail_cases(a):
    normal = fixture("r7-trx50-a-rails-apply")
    absent = fixture("r7-trx50-a-rails-parents")
    labels = list(a["labels"])
    previous = a["examples"]["words-1-192-65534-233"]["observed"]["labels"]
    for present, backend, d2 in product((False, True), (0, 1), (False, True)):
        for apply in ((False, True) if present else (False,)):
            for stop in (("", "vsoc", "soc_offset", "mc") if present else ("", "mc")):
                cap = deepcopy(normal if present else absent)
                data = cap["inputs"]
                data.update({"backend_selector": backend, "probe_d2": d2, "prior_display": previous})
                if not apply:
                    cap["action"] = "fallback-rail-refresh"
                    data.pop("edits", None)
                pick = ("apply-1-1001-1301" if apply else "route-1-1") if present else "route-0-0"
                reference = ["A/" + pick]
                if stop:
                    reference.append("A/words-1-192-65534-233")
                    data["pending_read"] = stop
                    data["standalone"][{"vsoc": "soc_word", "soc_offset": "soc_offset_word", "mc": "mc_word"}[stop]] = None
                    if stop == "soc_offset" and not apply:
                        reference.append("A/hold-1-read-offset-0")
                    elif stop == "mc" and apply:
                        reference.append("A/apply-hold-1")
                values = previous if stop else a["examples"][pick]["observed"]["labels"]
                want = {"detail": "pending " + stop if stop else "returned",
                        "show/d1_5": "102", "show/d1_6": "100", "visible/d1_6": d2,
                        "sequence": (["rail_notice"] if apply else []) + ["rail_refresh", "d1_5", "d1_6"] + labels,
                        "edit_order": ["lineEdit_2", "lineEdit_7"] if apply else []}
                for name in labels:
                    want["show/" + name] = values[name]
                    if stop:
                        want["raw/" + name] = ""
                yield case("post-clock rails", f"{present}/{backend}/{d2}/{apply}/{stop or 'returned'}",
                           cap, want, observations=reference)


def first_capture(native, template):
    cap = deepcopy(template)
    data = cap["inputs"]
    data.update({"probe_6c": native["six_c"], "responds_at_d2": native["d2"],
                 "checked": native["checked"], "edits": native["edits"]})
    old = data["before_apply"]
    old["rail_bytes"] = dict(zip(("c1v0", "pll"), native["rail_bytes"]))
    old["enable_ec"] = dict(zip(("58", "5c", "59", "5d"), native["enable_bytes"]))
    for phase, delta in (("opening", 5), ("readback", 0)):
        sample = data[phase]
        sample["voltage_mv"] = dict.fromkeys(sample["voltage_mv"], 0)
        soc, misc = (15, 25) if native["six_c"] else (-10, 20)
        offsets = [-5, soc, -15, misc]
        sample["offset_mv"] = dict(zip(("core0", "soc", "core1", "misc"), (n + delta for n in offsets)))
    if native["after_modal"] is None:
        data["readback"].pop("enable_byte", None)
    else:
        data["readback"]["enable_byte"] = native["after_modal"]
    return cap


def first_cases(b):
    primary = fixture("r7-trx50-b-fallback-first-apply")
    inputs = {r["name"]: r["input"] for r in b["cases"]}
    witnesses = b["full_witnesses"]
    controls = b["source"]["controls_in_gate_order"]
    gate_order = [row["control"]["value"] for row in controls]
    form = [row["control"]["value"] for row in sorted(controls, key=lambda r: int(r["ui_offset"], 16))] + ["checkBox"]
    captions = {row["control"]["value"]: row["caption"]["value"] for row in controls}
    for name, src in witnesses.items():
        n = inputs[name]
        cap = first_capture(n, primary)
        want = {"edit_order": form, "requests": [k for k in src["gates"] if k in n["edits"]],
                "visible/d1_6": src["clk0_visible"], "enable": int(src["display"]["checkBox"]),
                "show/requested_checkBox": truth(src["at_modal"]["checkBox"]),
                "tmc": [True, 384, "lineEdit_17" in n["edits"], src["tmc_word"]]}
        for phase, prefix in (("constructor_display", "opening_"), ("display", "")):
            for key, value in src[phase].items():
                field = key if key == "label_48" else prefix + key
                want["show/" + field] = display(value)
        for key, receiver, method, value in src["helper_calls"]:
            want["raw/request_" + key] = receiver + " " + method
            if int(value) != value:
                raise ValueError("Nonintegral first-button helper argument in source record")
            want["show/request_" + key] = str(int(value))
        for key in gate_order:
            label = src["display"]["label_49"] if key == "lineEdit_23" else captions[key]
            want["editor/" + key] = [label, n["edits"].get(key, ""), -1, -1]
        want["editor/checkBox"] = ["Enable", str(int(n["checked"])), 0, 1]
        want["sequence"] = ["pushButton"] + [step[1] for step in src["flow"] if step[0] == "publish"]
        yield case("recorded first Apply", name, cap, want, observations=["B/" + name])

    all_source = witnesses["6c-absent/all"]
    ordinary = inputs["6c-absent/all"]["edits"]
    blocks = dict(all_source["guard_reads"])
    request_values = {k: str(int(v)) for k, v in ordinary.items()}
    rail_numbers = {r[1]: str(r[2]) for r in all_source["rail_io"] if r[0] == "write"}
    request_values.update({"lineEdit_4": rail_numbers[2], "lineEdit_12": rail_numbers[1],
                           "lineEdit_17": str(all_source["tmc_word"])})
    full = (1 << len(gate_order)) - 1
    masks = {0, full}
    for i, key in enumerate(gate_order):
        masks.update((1 << i, full ^ (1 << i)))
        for blocker in set(blocks.values()):
            masks.add((1 << i) | (1 << gate_order.index(blocker)))
    for sixc, mask in product((False, True), sorted(masks)):
        cap = deepcopy(primary)
        cap["inputs"]["probe_6c"] = sixc
        edits = {key: ordinary[key] if mask & 1 << i else "" for i, key in enumerate(gate_order)}
        selected = [key for key in gate_order if edits[key]]
        edits["checkBox"] = str(int(sixc))
        want = {"edit_order": form, "requests": selected, "show/requested_checkBox": truth(sixc),
                "show/checkBox": "false", "raw/checkBox": "160", "enable": 0,
                "tmc": [True, 384, bool(edits["lineEdit_17"]), all_source["tmc_word"] if edits["lineEdit_17"] else 384]}
        for key in gate_order:
            caption = "-15" if key == "lineEdit_23" else captions[key]
            want["editor/" + key] = [caption, edits[key], -1, -1]
            if edits[key]:
                want["show/request_" + key] = request_values[key]
                if key in blocks:
                    want["blocked/request_" + key] = bool(edits[blocks[key]])
                    if edits[blocks[key]]:
                        want["raw/request_" + key] = "blocked by " + blocks[key]
        want["editor/checkBox"] = ["Enable", edits["checkBox"], 0, 1]
        want["sequence"] = ["opening_checkBox"] + ["request_" + key for key in selected] + [
            "requested_checkBox", "pushButton", "d1_5", "d1_6", "label_49", "checkBox"]
        yield case("twelve-editor masks", f"{sixc}/{mask:03x}", cap, want, edits=edits,
                   observations=["B/6c-absent/all"])

    for number, requested in product(range(256), (False, True)):
        cap = deepcopy(primary)
        data = cap["inputs"]
        data["checked"] = not requested
        data["opening"]["enable_byte"] = number ^ 8
        data["before_apply"]["enable_ec"]["5d"] = number ^ 255
        data["readback"]["enable_byte"] = number
        visible = bool(number & 8)
        want = {"raw/opening_checkBox": str(number ^ 8), "show/opening_checkBox": truth(not visible),
                "editor/checkBox": ["Enable", str(int(requested)), 0, 1],
                "show/requested_checkBox": truth(requested), "raw/checkBox": str(number),
                "show/checkBox": truth(visible), "enable": int(visible)}
        yield case("independent Enable byte", f"{number}/{requested}", cap, want,
                   edits={"checkBox": str(int(requested))}, observations=["B/6c-present/new-enable-sample-1"])
    for old, requested in product((0, 7, 8, 15, 247, 255), (False, True)):
        cap = deepcopy(primary)
        data = cap["inputs"]
        del data["readback"]["enable_byte"]
        data["before_apply"]["enable_ec"]["5d"] = old
        after = old | 8 if requested else old & ~8
        yield case("Enable without independent readback", f"{old}/{requested}", cap,
                   {"raw/checkBox": str(after), "show/checkBox": truth(requested), "enable": int(requested)},
                   edits={"checkBox": str(int(requested))}, observations=["B/6c-absent/all"])

    for mv, offset in product((750, 751, 2299, 2300), (-5, 0, 5)):
        cap = deepcopy(primary)
        want = {}
        for phase, v, off, prefix in (("opening", mv, offset, "opening_"), ("readback", 3050 - mv, -offset, "")):
            for rail, off_key, voltage_label, offset_label in (
                    ("vsoc", "soc", "label_9", "label_42"), ("vcore0", "core0", "label_8", "label_40")):
                cap["inputs"][phase]["voltage_mv"][rail] = v
                cap["inputs"][phase]["offset_mv"][off_key] = off
                absolute = 751 <= v <= 2299 or off == 0
                want["show/" + prefix + voltage_label] = str(v if absolute else 0)
                want["show/" + prefix + offset_label] = str(0 if absolute else off)
        yield case("opening and readback voltage cutoffs", f"{mv}/{offset}", cap, want)


def feedback_cases(c):
    for edition, name in (("elf", "linux"), ("pe", "windows")):
        source = c["editions"][edition]
        template = fixture(f"r7-trx50-c-{name}-apply")
        complete = {(row["sixc"], row["d2"]): row for row in source["all_eight"]}
        for row in source["checkpoints"] + source["all_eight"]:
            present, d2 = row["sixc"], row["d2"]
            full = complete[present, d2]
            stop = row.get("point", "")
            cap = deepcopy(template)
            data = cap["inputs"]
            data.update({"probe_6c": present, "responds_at_d2": d2, "edits": full["edits"]})
            data.pop("mock_accepts_ocp", None)
            data["enable_byte"] = 168
            # A different previous value in every widget makes unintended publication observable.
            trace = [[x[1], display(x[2])] for x in full["trace"] if x[0] == "publish"]
            state = row.get("state", full["readback"])
            names = list(dict.fromkeys([key for key, _ in trace] + list(state) + ["label_48", "label_49"]))
            prior = {k: (False if k == "checkBox" else str(70 + i)) for i, k in enumerate(names)}
            data["prior_display"] = prior
            if stop:
                data["checkpoint"] = stop
            if stop in ("before-request:lineEdit_14", "modal-open"):
                sent = []
            elif stop == "before-read:secondary.ocp1":
                sent = [pair for pair in trace if pair[0] in ("d1_5", "d1_6")]
            elif stop == "before-publish:label_23":
                sent = trace[:next(i for i, entry in enumerate(trace) if entry[0] == "label_23")]
            elif stop == "before-enable":
                sent = trace[:-1]
            else:
                sent = trace
            visible = {**{k: display(v) for k, v in prior.items()}, **dict(sent)}
            want = {"publication": sent, "visible/d1_6": d2, "enable": -1 if stop else 1}
            for key, value in visible.items():
                want["show/" + key] = value
            # The checkpoint record independently includes the held second section and prior clocks.
            for key, value in state.items():
                expected = display(prior[key] if value == "previous" else value)
                if visible[key] != expected:
                    raise ValueError(f"Conflicting original observations for {edition} {stop} {key}")
            ref = f"C/{edition}/{int(present)}/{int(d2)}"
            refs = [ref + "/all-eight"]
            if stop:
                refs.append(ref + "/" + stop)
            yield case("edition-specific feedback checkpoints", f"{name}/{present}/{d2}/{stop or 'returned'}",
                       cap, want, observations=refs)
            if not stop:
                # The normal getter results distinguish the source. Now make all three return the same
                # level so an apparently correct screen cannot hide using the other edition's receiver.
                original_level = full["readback"]["label_32"]
                sources = [call[1] for call in full["trace"] if call[0] == "read" and str(call[2]) == original_level]
                if len(sources) != 1:
                    raise ValueError("Cannot pair original VDDIO LL display with one getter")
                for receiver in ("secondary.ll2", "local-B.ll2", "third.ll"):
                    data["readbacks"][receiver] = 5
                yield case("equal data from different edition receivers", f"{name}/{present}/{d2}", cap,
                           {"show/label_32": "5", "raw/label_32": sources[0], "raw/read_label_32": sources[0],
                            "visible/d1_6": d2}, observations=refs)


def published(ordered, values, initial, previous_enable, enable, n, opening):
    count = min(n, len(ordered))
    previous = initial[:len(ordered)]
    want = {"show/published_labels": str(count), "show/enable_read_returned": truth(n >= 15),
            "show/checkbox_setter_returned": truth(n == 16), "raw/first_refresh": truth(opening),
            "show/first_refresh": truth(opening and n < 16),
            "raw/checkBox": str(enable) if n >= 15 else "No current read return",
            "show/checkBox": (truth(bool(enable & 8)) if n == 16 else
                              "Unobserved" if previous_enable is None else truth(previous_enable)),
            "enable": int(bool(enable & 8)) if n == 16 else -1}
    for i, key in enumerate(ordered):
        want["raw/" + key] = values[i]
        want["show/" + key] = values[i] if i < count else previous[i]
    return want


def named_cases(d):
    ordered = d["publication_order"][:14]
    initial = [d["sources"]["initial_retranslate"]["pe"]["controls"][key]["text"] for key in ordered]
    examples = {r["step"]: r for r in d["examples"]}
    histories = defaultdict(list)
    previous = {}
    for row in d["cases"]:
        board = "wrx90e" if "WRX90E" in row["board"] else "trx50"
        d2, sixc = row["d2"], row["probe_6c"]
        key = (board, d2, sixc)
        ex = examples[row["step"]]
        observations = d["traces_by_sha256"][row["pe_trace_sha256"]]
        source_id = f"D/PE/{board}/{int(d2)}/{int(sixc)}/{row['step']}"
        names, values = zip(*[(r[1], r[2]) for r in observations if r[0] == "label"])
        enable = observations[-2][2]
        if list(names) != ordered or bool(enable & 8) != observations[-1][2]:
            raise ValueError("Inconsistent original named publication")
        cap = fixture("r7-trx50-d-opening")
        cap["board"], cap["dmi_product"] = board, row["board"]
        data = cap["inputs"]
        data["readings"] = dict(zip(ordered, map(int, values)))
        data["enable"] = enable
        opening = row["step"] == "open"
        prior = previous.get(key)
        if bool(prior) == opening:
            raise ValueError("Original histories do not start with an opening refresh")
        before, prev_enable = (initial, None) if opening else (prior[0], bool(prior[1] & 8))
        if prior:
            data["previous"] = {"readings": dict(zip(ordered, map(int, prior[0]))), "enable": prior[1]}
        sample = deepcopy(d["captures"][row["capture"]])
        sample["edits"] = ex["edits"]
        histories[key].append(sample)
        for n in range(17):
            data["completed_events"] = n
            want = published(ordered, values, before, prev_enable, enable, n, opening)
            refs = [source_id]
            if not d2 and not sixc:
                for hold in ex["pe_pauses"]:
                    if hold["completed_events"] == n:
                        screen = [want["show/" + k] for k in ordered]
                        checkbox = want["show/checkBox"]
                        screen.append(None if checkbox == "Unobserved" else checkbox == "true")
                        if hold["view"] != screen:
                            raise ValueError("Derived publication prefix differs from the recorded PE stop")
                        refs.append("D/PE/held/" + row["step"])
            label = f"{board}/D2={int(d2)}/6c={int(sixc)}/{row['step']}/{n}"
            yield case("named publication prefixes", label, cap, {**want, "edit_order": []}, observations=refs)
            if n in (0, ex["pe_pauses"][0]["completed_events"], 14, 15, 16):
                acq = deepcopy(cap)
                acq["action"] = "mb2-named-refresh"
                steps = deepcopy(histories[key])
                if n < 16:
                    steps[-1]["stop_before"] = ("label/" + ordered[n] if n < 14 else
                                                "checkbox/read" if n == 14 else "checkbox/set")
                acq["inputs"] = {"original_os": "windows", "responds_at_d2": d2,
                                 "responds_at_6c": sixc, "refreshes": steps}
                # With empty clock edits after construction the PE retains its first measured clock text.
                clock = histories[key][0]["clocks"]
                want.update({"visible/d1_6": d2, "show/d1_5": format(clock[0 if d2 else 2], "g"),
                             "show/d1_6": format(clock[1], "g") if d2 else "",
                             "raw/d1_5": "QLineEdit::setText" if opening else "Previous edit",
                             "raw/d1_6": "QLineEdit::setText" if opening and d2 else "Previous edit"})
                yield case("named acquisition into shared publication", label, acq, want, observations=refs)
        previous[key] = (values, enable)

    # Make every old and incoming label distinguishable even when the fixed-source arrays agree.
    for prior_enable, n in product((32, 40), range(17)):
        cap = fixture("r7-trx50-d-opening")
        data = cap["inputs"]
        values = [str(data["readings"][k]) for k in ordered]
        before = [str(int(v) + 1) for v in values]
        data.update({"previous": {"readings": dict(zip(ordered, map(int, before))), "enable": prior_enable},
                     "enable": prior_enable ^ 8, "completed_events": n})
        want = published(ordered, values, before, bool(prior_enable & 8), data["enable"], n, False)
        yield case("all named labels change", f"{prior_enable}/{n}", cap, want)


def invalid_cases():
    groups = {"a": "r7-trx50-a-rails-pending", "b": "r7-trx50-b-fallback-first-apply",
              "cpe": "r7-trx50-c-windows-apply", "celf": "r7-trx50-c-linux-apply",
              "d": "r7-trx50-d-opening"}
    for key, filename in groups.items():
        base = fixture(filename)
        for name, target, value in (("edition", "inputs/source", "windows" if key in ("a", "b", "celf") else "linux"),
                                    ("wrong DMI case", "dmi_product", ("Pro WS trx50-SAGE WIFI" if key == "d"
                                                                      else "Pro WS TRX50-SAGE WIFI")),
                                    ("other vendor", "pci_vendor", 0x8086)):
            changed = deepcopy(base)
            if name == "edition" and key == "d":
                changed["inputs"]["original_os"] = value
            elif target.startswith("inputs/"):
                changed["inputs"][target.split("/")[1]] = value
            else:
                changed[target] = value
            yield case("edition and envelope rejection", f"{key}/{name}", changed, {}, reject=True)
        yield case("edit contract rejection", key, base, {}, edits={"unavailable": "1"}, reject=True)
        if key in ("a", "d"):
            yield case("edit contract rejection", key + "/known read-only editor", base, {},
                       edits={"lineEdit_2": "1050"}, reject=True)
        packed = compact(base)
        for size in (len(packed) // 2, len(packed) - 1, len(packed), 65535, 65536, 65537):
            raw = packed[:size] if size < len(packed) else packed.ljust(size)
            yield case("capture length", f"{key}/{size}", base, {}, text=raw, reject=not len(packed) <= size <= 65536)
    cap = fixture(groups["b"])
    for checks in ("", "-1", "2", "true"):
        yield case("edit contract rejection", "checkBox/" + checks, cap, {}, edits={"checkBox": checks}, reject=True)
    named = fixture(groups["d"])
    for n in (-1, 17, 15.5, "16"):
        cap = deepcopy(named)
        cap["inputs"]["completed_events"] = n
        yield case("typed publication rejection", "count/" + str(n), cap, {}, reject=True)
    for n in (14, 15, 16):
        cap = deepcopy(named)
        cap["inputs"]["completed_events"] = n
        del cap["inputs"]["enable"]
        yield case("missing completed Enable reply", str(n), cap, {"enable": -1}, reject=n >= 15)
    for os, capture in (("linux", "r7-trx50-c-linux-partial"), ("windows", "r7-trx50-c-windows-refresh")):
        for stop, remove, ok in (("before-read:secondary.ocp1", "secondary.ocp1", True),
                                 ("before-read:secondary.ocp1", "primary.ocp1", False),
                                 ("before-enable", "enable_byte", True), ("returned", "enable_byte", False)):
            cap = fixture(capture)
            data = cap["inputs"]
            if stop == "returned":
                data.pop("checkpoint", None)
            else:
                data["checkpoint"] = stop
            (data if remove == "enable_byte" else data["readbacks"]).pop(remove, None)
            yield case("missing fallback replies", f"{os}/{stop}/{remove}", cap, {"enable": -1}, reject=not ok)


def actual_values(out, wanted):
    fields = {r[0]: r[1:] for r in out["fields"]}
    editors = {r[0]: r[1:] for r in out["editors"]}
    if len(fields) != len(out["fields"]) or len(editors) != len(out["editors"]):
        raise ValueError("Duplicate public control names")
    parts = {"raw": 1, "show": 2, "visible": 3}
    for key in wanted:
        if "/" in key:
            kind, name = key.split("/", 1)
            if kind == "editor":
                yield key, editors[name]
            elif kind == "blocked":
                yield key, fields[name][1].startswith("blocked by ")
            else:
                yield key, fields[name][parts[kind]]
        elif key == "accepted":
            yield key, out["error"] == 0
        elif key == "edit_order":
            yield key, list(editors)
        elif key == "field_order":
            yield key, list(fields)
        elif key == "requests":
            yield key, [k[len("request_"):] for k in fields if k.startswith("request_")]
        elif key == "sequence":
            yield key, [k for k in fields if k in wanted["sequence"]]
        elif key == "publication":
            yield key, [[row[2], row[3]] for row in out["fields"] if row[0].startswith("publication_")]
        else:
            yield key, out[key]


def exercise(probe, oracle):
    cases = [*rail_cases(oracle["a"]), *first_cases(oracle["b"]), *feedback_cases(oracle["c"]),
             *named_cases(oracle["d"]), *invalid_cases()]
    cases.sort(key=lambda r: sha((r.group + "/" + r.name).encode()))
    identifiers = [(r.group, r.name) for r in cases]
    if len(set(identifiers)) != len(cases):
        raise ValueError("Repeated matrix case names")
    # Each repeated load has an intervening rejected public edit and must reproduce the entire public result.
    repeats = []
    for group in ("recorded first Apply", "post-clock rails", "edition-specific feedback checkpoints",
                  "named publication prefixes", "named acquisition into shared publication"):
        original = next(r for r in cases if r.group == group)
        bad = next(r for r in cases if r.group == "edit contract rejection")
        for operation in (original, bad, original):
            repeats.append(Case("same-process recovery", f"{group}/{len(repeats)}", operation.text,
                                operation.edits, operation.expect, operation.observations))
    cases += repeats
    requests = [(r.text, compact(r.edits)) for r in cases]
    protocol = "".join(capture + "\n" + edits + "\n" for capture, edits in requests)
    completed = subprocess.run([str(probe.resolve())], input=protocol.encode(), capture_output=True, check=True)
    lines = completed.stdout.splitlines()
    if len(lines) != len(cases):
        raise ValueError("Wrong number of public probe results")
    summary = defaultdict(Counter)
    refs, seen, results = set(), {}, hashlib.sha256()
    padded = defaultdict(list)
    counts = Counter()
    for r, request, line in zip(cases, requests, lines):
        out = json.loads(line)
        where = r.group + "/" + r.name
        try:
            for key, value in actual_values(out, r.expect):
                if value != r.expect[key]:
                    raise ValueError(f"{key}: {value!r} != {r.expect[key]!r}")
        except (KeyError, ValueError) as exc:
            raise ValueError(f"{where}: {exc} ({out['detail']})") from exc
        observed = sha(compact(out).encode())
        if request in seen:
            if seen[request] != observed:
                raise ValueError(f"{where}: Identical request produced different public state")
            counts["identical_request_full_result_comparisons"] += 1
        seen[request] = observed
        if r.group == "capture length" and r.expect["accepted"]:
            padded[r.text.rstrip(" ")].append(observed)
        results.update((where + "\t" + observed + "\n").encode())
        stats = summary[r.group]
        stats["accepted" if r.expect["accepted"] else "rejected"] += 1
        stats["assertions"] += len(r.expect)
        counts["decode_calls" if r.edits is None else "edit_calls"] += 1
        refs.update(r.observations)
    for variants in padded.values():
        if len(variants) != 3 or len(set(variants)) != 1:
            raise ValueError("Trailing whitespace within the capture limit changed public state")
        counts["capture_padding_full_result_comparisons"] += len(variants) - 1
    counts.update({"public_calls": len(cases), "unique_public_requests": len(seen),
                   "accepted": sum(v["accepted"] for v in summary.values()),
                   "rejected": sum(v["rejected"] for v in summary.values()),
                   "expected_value_assertions": sum(v["assertions"] for v in summary.values()),
                   "control_uniqueness_checks": 2 * len(cases), "new_original_executions": 0})
    return {"counts": dict(sorted(counts.items())),
            "by_group": {k: dict(sorted(v.items())) for k, v in sorted(summary.items())},
            "distinct_source_records_referenced_by_cases": dict(sorted(Counter(k[0] for k in refs).items())),
            "public_result_sha256": results.hexdigest()}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows-pe", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    dest = parser.add_mutually_exclusive_group(required=True)
    dest.add_argument("--output", type=Path)
    dest.add_argument("--check", type=Path)
    args = parser.parse_args()
    oracle, sources = read_oracles(args.linux_zip, args.windows_pe)
    report = {"schema": 1, "platform": "TRX50", "baseline": oracle["a"]["baseline"], "sources": sources,
              "method": "Call decodeBoardPanelCapture and simulateBoardPanelEdit in one interleaved process. "
                        "Use recorded original callbacks and field values as an independent oracle. "
                        "Generate the extra prefix, editor-mask, byte and parser cases only for the C++ model.",
              "verification_builds": ["Registered octool_core CMake target, MSVC Release, with the project board_panel.cpp.",
                        "Private Clang and MSVC preintegration builds linking the baseline core, five TR5 "
                        "implementation files and the proposed registration rows. Both reproduced the integrated "
                        "public results, including ordering, visibility and diagnostic text."],
              "observations": [
                  "The Linux fallback first button exposes twelve independently editable text values and Enable. "
                  "The source request, the retained text and the independently captured post-modal byte are checked separately.",
                  "Both clock setters survive a pending fallback rail read. The previous five rail labels persist until "
                  "the completed refresh. Linux and Windows second-button captures retain their own readback sources.",
                  "Both named Windows identities retain each untouched label and the prior Enable state. "
                  "The fifteenth return exposes the new byte and the sixteenth changes the checkbox. "
                  "The full named acquisition and the post-clock capture use the same sixteen-return publication."],
              "limits": [
                  "The original image checks hash already identified address windows. Original instruction executions "
                  "belong to the four source reports. Generated permutations and rejection cases are model evidence.",
                  "Windows fallback first-button and Linux named edit-gated acquisition have no authoritative "
                  "equivalent in this model. Firmware, physical rail mapping, write acceptance, paint timing and "
                  "real devices were outside this check."],
              **exercise(args.probe, oracle)}
    if args.output:
        with args.output.open("w", newline="\n", encoding="utf-8") as handle:
            handle.write(json.dumps(report, indent=2, ensure_ascii=False) + "\n")
    elif report != json.loads(args.check.read_bytes()):
        raise SystemExit("Stored TRX50 state report differs")
    print(json.dumps(report["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

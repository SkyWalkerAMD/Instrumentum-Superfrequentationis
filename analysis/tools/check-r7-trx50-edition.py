#!/usr/bin/env python3
"""Compare successful TRX50 ELF/PE widget calls to real C++ board-panel output.

--probe is analysis/tools/r6-workstation-boundary-probe.cpp linked with cli/json.cpp
and octool_core. The only inputs sent to emulated originals are ordinary, fixed
inputs. Invalid or incomplete captures are confined to the C++ stream.
"""

import argparse
from collections import Counter
from collections.abc import Callable
from copy import deepcopy
from dataclasses import dataclass
import hashlib
from itertools import product
import json
from pathlib import Path
import runpy
import subprocess
from zipfile import Path as ZipPath, ZipFile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
A, B, C, D = (runpy.run_path(str(HERE / f"replay-r7-trx50-{track}.py")) for track in "abcd")
COMMON = D["COMMON"]
NAMED = "Pro WS TRX50-SAGE WIFI"
FALLBACK = "Pro WS trx50-SAGE WIFI"


def compact(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True)


def fingerprint(value):
    return hashlib.sha256(compact(value).encode()).hexdigest()


def text(value):
    if isinstance(value, bool):
        return str(value).lower()
    return "Unobserved" if value is None else str(value)


def same(actual, expected, location):
    if actual == expected:
        return
    if isinstance(actual, list) and isinstance(expected, list):
        for i, (observed, wanted) in enumerate(zip(actual, expected)):
            if observed != wanted:
                raise ValueError(f"{location} row {i}: {observed!r} != {wanted!r}")
    raise ValueError(f"{location}: {actual!r} != {expected!r}")


def fixture(name):
    return json.loads((ROOT / "analysis/fixtures" / name).read_bytes())


def capture(action, inputs, named=False, edition="elf"):
    envelope = dict(schema=1, board="trx50" if named else "tr5", pci_vendor=0x1022,
                    dmi_product=NAMED if named else FALLBACK, action=action)
    if not named:
        route = dict(source="linux", tr5_bdf=0, shimada=False) if edition == "elf" else dict(
            source="windows", root_device_id=0x14a4, tr5_menu_flag=False)
        inputs = {**inputs, **route}
    return {**envelope, "inputs": inputs}


def menus(pe, elf):
    """Run only the successful upper-case and lower-case product routes on each edition."""
    routes = runpy.run_path(str(HERE / "check-r5-tr5-board-boundaries.py"))
    menu = routes["MENU"]
    code = menu["load_fixture"]()
    for function in code["functions"]:
        same(elf.read(function["address"], function["size"]), bytes.fromhex(function["code_hex"]),
             "ELF menu fixture bytes")
    result = {}
    for product_name, bdf, device_id in ((NAMED, -1, 0), (FALLBACK, 0, 0x14a4)):
        machine = menu["MenuMachine"](code, dict(board=product_name, vendor=0x1022, tr5_bdf=bdf, shimada=False))
        same(machine.run(menu["AMD"])["outcome"], "returned", product_name)
        linux = machine.panels[0]
        windows = routes["windows_menu"](pe, product_name, 0x1022, device_id, 0)
        win_site, = windows["constructor_calls"]
        result[product_name] = {
            "elf": {"panel": linux["panel"], "constructor_call": hex(linux["call_site"]), "matched_bdf": bdf,
                    "additional_panels": [p["panel"] for p in machine.panels[1:]]},
            "pe": {"panel": windows["panel"], "constructor_call": win_site, "root_device_id": hex(device_id),
                   "observation_boundary": "first board constructor"},
        }
    return result


def fields(out):
    return [(*field, caption) for field, caption in zip(out["fields"], out["labels"], strict=True)]


@dataclass
class Case:
    name: str
    track: str
    edition: str
    data: dict
    project: Callable[[dict], list]
    expected: list


def rail_output(out):
    sequence, amd, third, labels = [], [], [], []
    phases = {"rail_notice": "Applied!", "rail_refresh": "refresh", "d1_5": "clock1", "d1_6": "clock0"}
    for key, raw, display, _, caption in fields(out):
        if key in phases:
            sequence.append(display if key == "rail_notice" else phases[key])
        elif key in A["UI"].values():
            labels.append([key, display])
            sequence.append(key)
        elif key.startswith("rail_amd_"):
            phase, operation = caption.split()
            transport, page, *_ = raw.split()
            amd.append([phase, transport, operation, int(page.removeprefix("page=")), int(display)])
        elif key.startswith("rail_third_"):
            third.append([caption, int(display)] if display else [caption])
    return ([["order", event] for event in sequence] + [["label", *row] for row in labels]
            + [["standalone", *row] for row in amd] + [["third", *row] for row in third])


def rails(image, auxiliary):
    default_backend = A["selector_initialization"](image)
    auxiliary["A_selector_initializer"] += 1
    sample_type = A["Sample"]
    samples = (sample_type(), sample_type(192, 0xfffe, 233, 0xf201, 0xfff8),
               sample_type(193, 1, 347, 0x00c8, 0xffff))
    for present in (False, True):
        panel = A["Window"](image, present, default_backend)
        auxiliary["A_ordinary_constructors"] += int(panel.first_refresh == 1)
        for mode, sample_index in product((0, 1), range(3) if present else (0,)):
            sample = samples[sample_index]
            for soc, mc in ((None, None), (1001, 1301)) if present and sample_index == 0 else ((None, None),):
                original = panel.run(sample, mode, soc, mc)
                words = dict(mc_word=sample.mc_word)
                inputs = dict(probe_6c=present, clock_readbacks=[102, 100], standalone=words)
                if mode:
                    inputs["backend_selector"] = mode
                if present:
                    words.update(soc_word=sample.soc_word, soc_offset_word=sample.soc_offset_word)
                    inputs["third"] = {"vddio_cd": [0xa5, 0x5a, sample.vddio_reply_word & 255,
                                                      sample.vddio_reply_word >> 8],
                                       "misc_offset_word": sample.misc_offset_word}
                else:
                    inputs["parents_mv"] = dict(vsoc=sample.alternate_soc_mv, soc_offset=sample.alternate_offset_mv,
                                                vddio=sample.alternate_vddio_mv, misc_offset=sample.alternate_misc_offset_mv)
                action = "fallback-rail-refresh"
                if soc is not None:
                    action = "fallback-rail-apply"
                    inputs["edits"] = dict(lineEdit_2=str(soc), lineEdit_7=str(mc))
                rows = [["order", event] for event in original["sequence"]]
                rows += [["label", *row] for row in original["labels"].items()]
                rows += [["standalone", *row] for row in original["typed_amd"]]
                rows += [["third", *row] for row in original["typed_third"]]
                yield Case(f"A/{int(present)}/{mode}/{sample_index}/{action}", "A", "elf",
                           capture(action, inputs), rail_output, rows)


def first_output(out):
    published, helpers = [], []
    result = {}
    for key, raw, display, visible, caption in fields(out):
        result[key] = display, visible
        widget = key.removeprefix("opening_")
        if widget in B["OBSERVED"]:
            published.append(["opening" if key != widget else "readback", widget, display])
        elif key == "pushButton":
            published.append(["modal", caption, display])
        elif key.startswith("request_") and "::" in raw:
            helpers.append([key.removeprefix("request_"), raw, int(display)])
    return [*published, *helpers, ["initial translation", result["translated_label_49"][0], result["label_48"][0]],
            ["CLK0 visible", result["label_45"][1], result["d1_6"][1]], ["TMC word", int(result["tmc_stored_word"][0])],
            *[["editor", name, val] for name, val in sorted(out["edits"].items())]]


def first_button(elf_path, auxiliary, instrumentation):
    machine = B["FirstApply"](elf_path)
    base = fixture("r7-trx50-b-fallback-first-apply.json")["inputs"]
    for name, config in B["cases"]():
        original = machine.apply(config)
        auxiliary["B_constructors_including_initial_refresh"] += original["constructor_flow"].count(["refresh"])
        inp = deepcopy(base)
        before = inp["before_apply"]
        inp.update(probe_6c=config["six_c"], responds_at_d2=config["d2"], checked=config["checked"], edits=config["edits"])
        before["rail_bytes"] = dict(zip(("c1v0", "pll"), config["rail_bytes"]))
        before["enable_ec"] = dict(zip(("58", "5c", "59", "5d"), config["enable_bytes"]))
        if config["after_modal"] is None:
            del inp["readback"]["enable_byte"]
        else:
            inp["readback"]["enable_byte"] = config["after_modal"]
        # The normal reader stubs use zero absolute voltages, independent signed offsets
        # and a +5 mV shift on the opening sample.
        sixc = config["six_c"]
        for phase, adjust in (("opening", 5), ("readback", 0)):
            sample = inp[phase]
            sample["voltage_mv"] = dict.fromkeys(sample["voltage_mv"], 0)
            values = (-5, 15 if sixc else -10, -15, 25 if sixc else 20)
            sample["offset_mv"] = {k: v + adjust for k, v in zip(("core0", "soc", "core1", "misc"), values)}
        rows = []
        for phase, trace, display in (("opening", original["constructor_flow"], original["constructor_display"]),
                                      ("readback", original["flow"], original["display"])):
            for event in trace:
                if event[0] == "publish" and event[1] in B["OBSERVED"]:
                    rows.append([phase, event[1], text(display[event[1]])])
                elif event[0] == "modal":
                    rows.append(event)
        rows.extend([editor, f"{role} {method}", int(value)] for editor, role, method, value in original["helper_calls"])
        rows.extend([["initial translation", original["translated"]["label_49"], original["display"]["label_48"]],
                     ["CLK0 visible", *[k not in original["hidden_widgets"] for k in ("label_45", "d1_6")]],
                     ["TMC word", original["tmc_word"]]])
        retained = {k: machine.inputs[k] for k in B["EDITS"]}
        retained["checkBox"] = str(int(original["at_modal"]["checkBox"]))
        rows.extend(["editor", k, v] for k, v in sorted(retained.items()))
        yield Case("B/" + name, "B", "elf", capture("fallback-first-apply", inp), first_output, rows)
    instrumentation["B_ELF"] = {"routine_counters": len(machine.pc_counts),
                                "instruction_visits_within_those_routines": sum(sum(c.values()) for c in machine.pc_counts.values()),
                                "distinct_instruction_starts_within_those_routines": len(set().union(*machine.pc_counts.values()))}


def feedback_output(out):
    events, local, screen = [], {}, {}
    edits = out["edits"].copy()
    for key, raw, display, visible, caption in fields(out):
        screen[key] = display, visible
        if key == "apply_local_A":
            events.append(["apply"])
        if key.endswith(("_local_A", "_local_B")):
            local[raw] = int(display, 16)
        elif key.startswith("gate_"):
            events.append(["gate", raw])
        elif key.startswith("convert_"):
            events.append(["convert", key.removeprefix("convert_"), raw, int(display)])
        elif key.startswith("request_"):
            events.append(["request", key.removeprefix("request_"), raw, int(display), local.get(raw.partition(".")[0])])
        elif key.startswith("followup_"):
            events.append(["parent-follow-up", key.removeprefix("followup_"), raw])
        elif key == "messageBox":
            events.append(["modal", caption, display])
        elif key == "refresh":
            events.append(["refresh", raw])
        elif key.startswith("read_"):
            events.append(["read", raw, int(display), local.get(raw.partition(".")[0])])
        elif key.startswith("publication_"):
            events.append(["publish", raw, display == "true" if raw == "checkBox" else display])
        elif key in C["EDITS"]:
            edits[key] = display
    events.extend(["offset cell", k, screen[k][0]] for k in C["OFFSET_CONTROLS"])
    events.append(["CLK0 visible", screen["d1_6"][1], screen["label_45"][1]])
    events.extend(["retained edit", k, edits[k]] for k in C["EDITS"])
    return events


def feedback(image, edition, original_qt, observations, auxiliary, instrumentation):
    inventory = json.loads((ROOT / "docs/validation/r7-trx50-inventory.json").read_bytes())["panels"]["tr5_mb"]
    panel = C["Window"](image, edition, inventory, original_qt)
    template = fixture("r7-trx50-c-windows-apply.json")["inputs"]
    for sixc, d2 in product((False, True), repeat=2):
        hidden = panel.visibility(d2, sixc)
        auxiliary["C_constructor_presence_slices"] += 1
        # All operands are normal, including the peer of the absent-6c alias.
        for action, mask in (("fallback-vrm-refresh", 0x10), ("fallback-vrm-feedback", 0),
                             ("fallback-vrm-feedback", 0x50), ("fallback-vrm-feedback", 0xff)):
            explicit = action == "fallback-vrm-refresh"
            enabled = not explicit
            trace, state = panel.run(sixc=sixc, d2=d2, mask=mask, slot=0 if explicit else 2,
                                     enabled=enabled, prior={"label_48": "TMC", "label_49": "Core1 Offset"})
            inputs = dict(probe_6c=sixc, responds_at_d2=d2,
                          edits=dict(panel.edits), readbacks=dict(C["CAPTURED"]), enable_byte=8 if enabled else 0,
                          clock_readbacks=template["clock_readbacks"], upper_display_mv=template["upper_display_mv"])
            rows = trace + [["offset cell", k, state[k]] for k in C["OFFSET_CONTROLS"]]
            rows.append(["CLK0 visible", "d1_6" not in hidden, "label_45" not in hidden])
            rows.extend(["retained edit", k, state[k]] for k in C["EDITS"])
            if mask == 0xff and not d2:
                observations[f"{edition}/6c-{int(sixc)}"] = {
                    "lineEdit_15_conversion": next(row[2:] for row in trace if row[:2] == ["convert", "lineEdit_15"]),
                    "loadline_readback_label_32": state["label_32"],
                    "last_two_offset_setters": [row[1:] for row in trace if row[0] == "publish"
                                                and row[1] in ("label_47", "label_49")],
                    "parent_followups": [row[1] for row in trace if row[0] == "parent-follow-up"],
                }
            yield Case(f"C/{edition}/{int(sixc)}/{int(d2)}/{action}/{mask}", "C", edition,
                       capture(action, inputs, edition=edition), feedback_output, rows)
    anchored = {int(s["rva"], 16) for group in panel.sites.values() for s in group}
    executed = set(panel.code_counts)
    instrumentation["C_" + edition.upper()] = {
        "hashed_function_spans": len(panel.spans), "named_controls_checked": len(panel.controls),
        "instruction_anchors_also_executed": len(anchored & executed),
        "instruction_anchors_checked_only_statically": len(anchored - executed),
        "instruction_visits_inside_instrumented_panel_ranges": sum(panel.code_counts.values()),
        "distinct_instruction_starts_inside_ranges": len(executed),
    }


class NamedLinux(D["LinuxPanel"]):
    """Record the two actual QLineEdit::setText arguments as well as the QLabel tail."""

    def __init__(self, *args):
        self.clock_values = {}
        super().__init__(*args)

    def callback(self, cpu, pc, size, data):
        if pc == 0xddc840:
            self.clock_values[D["CONTROL"][self.reg("RDI") - D["WIDGETS"]]] = self.texts[self.reg("RSI")]
        super().callback(cpu, pc, size, data)


def named_linux_capture(sample, d2, alt, levels, clock_bytes):
    def selectors(index):
        word, offset, mode = sample["selectors"][index]
        return [word >> 8, word & 255, mode] + ([offset >> 8, offset & 255] if index < 4 else [])

    devices = [{"raw": levels[n - 1]} for n in sample["loadline"][2 * alt:2 * alt + 2]]
    inputs = dict(ec_selector0=selectors(0), ec_selectors={str(i): selectors(i) for i in range(1, 5)},
                  smb_22=dict(zip(("1", "2"), sample["smb"])),
                  enable_ec={"58": 0, "5c": 0, "59": 0, "5d": sample["enable"]},
                  full_refresh=dict(responds_at_d2=d2, fd1=clock_bytes[0], fd0=clock_bytes[1],
                                    probe_status=0 if alt else 0xa1, devices=devices))
    return capture("full-refresh", inputs, named=True)


def named_output(out):
    result = []
    for key, _, value, visible, _ in fields(out):
        if key in ("d1_5", "d1_6"):
            result.append(["clock", key, value, visible])
        elif key in D["LABELS"]:
            result.append(["label", key, value])
        elif key == "checkBox":
            result.append(["checked", key, value == "true"])
    return result


def named(pe, elf, observations, auxiliary, instrumentation):
    source = D["read_source"](pe, elf)
    auxiliary["D_startup_retranslations"] = sum(row["returned"] for row in source["initial_retranslate"].values())
    rows = source["rows"]
    levels = runpy.run_path(str(HERE / "replay-r4-trx50-second-apply.py"))["LEVELS"]
    # These fixed divisor bytes give exact pairs (100,125) and (125,100). The
    # original panels receive the identical logical readings at the clock boundary.
    raw_clocks = {"a": ([0, 0, 0, 0, 100], [0, 0, 0, 0, 80]),
                  "b": ([0, 0, 0, 0, 80], [0, 0, 0, 0, 100])}
    samples = {"a": {**D["CAPTURES"]["display-a"], "clocks": [100, 125, 101]},
               "b": {**D["CAPTURES"]["display-b"], "clocks": [125, 100, 103]}}
    D["WIN"]["CAPTURES"].update(samples)
    series = [("open", "a", {}), ("empty", "b", {}),
              ("three-edits", "b", {"lineEdit_5": "1100", "lineEdit_21": "12", "lineEdit_8": "6"})]
    episodes, publications = [], []
    seen = {"elf": set(), "pe": set()}
    visits = Counter()
    for d2, alt in product((False, True), repeat=2):
        linux = NamedLinux(elf, d2, alt, rows)
        windows = D["WindowsPanel"](pe, d2, alt, rows)
        history = []
        for index, (step, sample_name, edits) in enumerate(series):
            sample = samples[sample_name]
            history.append({**sample, "edits": edits})
            opening = index == 0
            linux.refresh(opening, sample, None)
            windows.view.begin()
            win = windows.invoke(opening, sample_name, edits, None)
            name = f"D/{int(d2)}/{int(alt)}/{step}"
            for edition in ("elf", "pe"):
                if edition == "elf":
                    view, clocks = linux.view, linux.clock_values
                    data = named_linux_capture(sample, d2, alt, levels, raw_clocks[sample_name])
                else:
                    view, clocks = windows.view, win["clock_edits_on_return"]
                    data = capture("mb2-named-refresh", dict(original_os="windows", responds_at_d2=d2,
                                   responds_at_6c=alt, refreshes=deepcopy(history)), named=True)
                expected = [["clock", k, v, k == "d1_5" or d2] for k, v in clocks.items()]
                expected.extend(e for e in view.events if e[0] in ("label", "checked"))
                episodes.append(Case(f"{name}/{edition}", "D", edition, data, named_output, expected))
            # before[n] is read directly from the ordinary original setter callbacks,
            # at entry before the nth one changes the next widget.
            read, = (event for event in windows.view.events if event[0] == "read")
            publications.append((name, win["initial_gate"], sample["enable"], read[2],
                                 deepcopy(windows.view.before) + [windows.view.snapshot()]))
            if not d2 and not alt:
                observations[step] = {
                    "different_labels": [k for k in D["LABELS"] if windows.view.values[k] != linux.view.values[k]],
                    "label_8": {"elf": linux.view.values["label_8"], "pe": windows.view.values["label_8"]},
                    "label_12": {"elf": linux.view.values["label_12"], "pe": windows.view.values["label_12"]},
                    "enable": {"elf": linux.view.checked, "pe": windows.view.checked},
                }
        for edition, machine in (("elf", linux), ("pe", windows)):
            seen[edition].update(machine.seen)
            visits[edition] += machine.instructions
    for edition, addresses in seen.items():
        instrumentation["D_" + edition.upper()] = {
            "fixed_byte_windows": len(source["byte_windows"][edition]),
            "distinct_instruction_starts_inside_instrumented_ranges": len(addresses),
            "instruction_visits_inside_ranges": visits[edition],
        }
    return episodes, publications


def publication_output(out):
    entries = fields(out)
    result = [[key, display] for key, _, display, _, _ in entries]
    result.extend(["cached argument", key, raw] for key, raw, _, _, _ in entries if key in D["LABELS"])
    result.extend(["returned Enable byte", raw] for key, raw, _, _, _ in entries if key == "checkBox")
    return result


def publication_cases(observations, outputs):
    previous = None
    for name, first, enable, read, views in observations:
        # Feed the upstream C++ acquisition result to the separate Windows
        # publication action. All comparisons still use the real PE callbacks.
        acquisition = outputs[f"{name}/pe"]
        readings = {key: int(raw) for key, raw, _, _, _ in fields(acquisition) if key in D["LABELS"]}
        for n in (0, 7, 12, 14, 15, 16):
            data = dict(original_os="windows", readings=readings, completed_events=n, enable=enable)
            if not first:
                data["previous"] = previous
            values = views[n]
            expected = [[k, text(v)] for k, v in zip((*D["LABELS"], "checkBox"), values, strict=True)]
            expected.extend([["published_labels", str(min(n, 14))], ["enable_read_returned", text(n >= 15)],
                             ["checkbox_setter_returned", text(n == 16)], ["first_refresh", text(bool(first) and n < 16)]])
            expected.extend(["cached argument", k, v] for k, v in zip(D["LABELS"], views[-1][:-1], strict=True))
            expected.append(["returned Enable byte", str(read) if n >= 15 else "No current read return"])
            yield Case(f"{name}/publication-{n}", "D-publication", "pe", capture("mb2-named-publication", data, named=True),
                       publication_output, expected)
        previous = dict(readings=readings, enable=enable)


def probe(executable, cases):
    lines = "\n".join(compact(c) for c in cases) + "\n"
    proc = subprocess.run([str(executable.resolve())], input=lines.encode(), capture_output=True, check=True)
    results = [json.loads(line) for line in proc.stdout.splitlines()]
    same(len(results), len(cases), "C++ replies")
    return results


def compare(executable, cases, routes, counts, transcripts):
    outputs = {}
    for case, result in zip(cases, probe(executable, [c.data for c in cases]), strict=True):
        same(result["error"], 0, case.name + " C++ capture")
        same(result["panel"], routes[case.data["dmi_product"]][case.edition]["panel"], case.name + " original menu")
        actual = case.project(result)
        same(actual, case.expected, case.name)
        key = case.track + "/" + case.edition
        counts.setdefault(key, Counter()).update(cpp_calls=1, compared_output_records=len(actual), panel_checks=1)
        transcripts.append([case.name, result["panel"], fingerprint(case.data), fingerprint(actual)])
        outputs[case.name] = result
    return outputs


def model_only(executable, cases, outputs):
    healthy = {case.data["action"]: case for case in cases}
    dispatch = []
    for action, member, value in (("fallback-rail-apply", "source", "windows"),
                                  ("fallback-first-apply", "source", "windows"),
                                  ("mb2-named-publication", "original_os", "linux"),
                                  ("fallback-vrm-refresh", "readbacks", {}),
                                  ("mb2-named-publication", "completed_events", 17)):
        case = healthy[action]
        corrupted = deepcopy(case.data)
        corrupted["inputs"][member] = value
        dispatch.append((f"{action}/{member}", corrupted, case))
    data = [data for _, bad, recovery in dispatch for data in (bad, recovery.data)]
    out = probe(executable, data)
    for i, (kind, _, recovery) in enumerate(dispatch):
        rejected, next_output = out[2 * i:2 * i + 2]
        same([rejected["error"] != 0, rejected["fields"], rejected["labels"], rejected["edits"]],
             [True, [], [], {}], "model-only " + kind)
        same(next_output, outputs[recovery.name], "recovery " + kind)
    return {"cases": [kind for kind, _, _ in dispatch], "rejections": len(dispatch),
            "healthy_reloads_matching_full_previous_cpp_result": len(dispatch), "original_calls": 0}


def run(args, elf_path):
    elf = COMMON["Image"](elf_path, COMMON["ELF_SHA"])
    pe = COMMON["Image"](args.windows, COMMON["PE_SHA"])
    routes = menus(pe, elf)
    c_examples, d_examples, instrumentation = {}, {}, {}
    auxiliary = Counter()
    cases = [*rails(elf, auxiliary), *first_button(elf_path, auxiliary, instrumentation)]
    qt = C["QT"]
    for edition, image, converter in (("elf", elf, qt["OriginalQt"](elf_path)),
                                      ("pe", pe, qt["WindowsQtUnsigned"](args.qt_core or args.windows.with_name("Qt5Core.dll")))):
        cases.extend(feedback(image, edition, converter, c_examples, auxiliary, instrumentation))
    named_cases, observations = named(pe, elf, d_examples, auxiliary, instrumentation)
    cases.extend(named_cases)
    counts, transcripts = {}, []
    outputs = compare(args.probe, cases, routes, counts, transcripts)
    extra = list(publication_cases(observations, outputs))
    outputs.update(compare(args.probe, extra, routes, counts, transcripts))
    negative = model_only(args.probe, cases + extra, outputs)
    normal = Counter(case.track + "/" + case.edition for case in cases)
    same(len(transcripts), len(set(t[0] for t in transcripts)), "unique named comparisons")
    return {
        "schema": "octool.r7.trx50-edition.v1", "platform": "TRX50", "baseline": "ef0846966ca380b03d87546c1da618b506dde429",
        "method": "Original successful menu, constructor, Qt metacall, button and refresh instruction paths replay in Unicorn. "
                  "The bundled original executable is never started. The separate C++ process reads a full capture for each "
                  "comparison through decodeBoardPanelCapture. No saved original output or product-output constants supply "
                  "the expected event lists. Fourteen cached readouts from a verified C++ acquisition feed a second C++ "
                  "publication call, which is compared to the live PE callback snapshots at six boundaries.",
        "sources": {
            "ELF": {"path": "dist/octool-linux.zip!octool-linux/octool", "sha256": COMMON["ELF_SHA"],
                    "fallback_qt_dispatch": "0xa797a0", "fallback_ctor": "0x9c7100", "first_apply": "0x9c7460",
                    "second_apply": "0x9c8480", "fallback_refresh": "0x9c63d0", "named_dispatch": "0xa79950",
                    "named_refresh": "0x9cd670", "named_publication": "0x9cdb63"},
            "PE": {"path": "../octool-windows/Tool.exe", "sha256": COMMON["PE_SHA"], "image_base": "0x140000000",
                   "fallback_qt_dispatch_rva": "0xd9db40", "second_apply_rva": "0xce03c0",
                   "fallback_refresh_rva": "0xce1390", "named_dispatch_rva": "0xd9dcc0",
                   "named_refresh_rva": "0xce67a0", "named_publication_rva": "0xce70ca"},
            "PE_Qt5Core": {"sha256": COMMON["QT_SHA"], "unsigned_decimal_conversion_rva": "0xb68a0"},
            "cpp_probe": "analysis/tools/r6-workstation-boundary-probe.cpp + cli/json.cpp + octool_core",
        },
        "verification_scope": "The recorded probe uses the production decoders and a private ef08469 public dispatcher "
                              "with the seven relevant actions registered. The same comparison accepts an integrated "
                              "build of the public probe after central registration. The desktop GUI and CLI process "
                              "are outside this measurement.",
        "menus": routes,
        "counts": {
            "original_successful_menu_dispatches": sum(len(v) for v in routes.values()),
            "original_operation_scenarios_by_track_and_edition": dict(sorted(normal.items())),
            "original_operation_scenarios": sum(normal.values()),
            "original_auxiliary": dict(sorted(auxiliary.items())),
            "normal_cpp_calls_by_track_and_edition": {k: dict(v) for k, v in sorted(counts.items())},
            "normal_cpp_calls": len(transcripts), "compared_output_records": sum(c["compared_output_records"] for c in counts.values()),
            "model_only_rejections_and_reloads": negative["rejections"] + negative["healthy_reloads_matching_full_previous_cpp_result"],
            "total_cpp_calls": len(transcripts) + negative["rejections"] + negative["healthy_reloads_matching_full_previous_cpp_result"],
            "source_only_scenarios": 0, "hardware_transactions": 0,
        },
        "counting": "Each complete ordinary slot/constructor episode is one original operation scenario. "
                    "B also executes its opening constructor and C executes a presence slice once per probe pair. "
                    "D's PE acquisition and the six publication snapshots reuse the same original refresh. "
                    "Output records are normalized setter, getter, routing-detail or state rows. Menu checks are separate. "
                    "A reload of a valid C++ capture after an application-only rejection is counted only as a reload.",
        "original_instrumentation": instrumentation,
        "tracks": {
            "A": "ELF fallback independent parent/standalone voltage sources, constructor/default and explicitly captured "
                 "service selection, five voltage/offset text publications, normal two-editor Apply and readback.",
            "B": "ELF fallback first Apply, both controller selections, initial and post-modal display, original named "
                 "writer calls, form state, D2 visibility, TMC and the overwritten Core1 Offset caption.",
            "C": c_examples, "D": d_examples,
        },
        "model_only": negative,
        "normal_comparisons_sha256": fingerprint(transcripts),
        "limits": [
            "The fallback A rail protocol, voltage quantization and B first Apply button were measured only on the fixed ELF. "
            "The PE second Apply's nested refresh confirms some shared fields but does not establish those separate operations.",
            "A selector of one exercises a captured conditional branch. A physical UI path selecting it is unverified.",
            "The named Windows acquisition is edit-gated and its post-cache publication accepts Windows snapshots. "
            "The named Linux model uses its existing full-refresh action with fresh rail readings and mock clock bytes.",
            "The C upper-voltage inputs are already displayed values. Eight LL/OCP readers and two offset publications "
            "are verified separately against original typed calls. Timings, screen repaints, driver semantics, electrical "
            "readback and real-hardware acceptance are unmeasured.",
        ],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    parser.add_argument("--elf", type=Path, help="Extracted fixed ELF; by default read the ZIP member")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--qt-core", type=Path)
    target = parser.add_mutually_exclusive_group(required=True)
    target.add_argument("--output", type=Path)
    target.add_argument("--check", type=Path)
    args = parser.parse_args()
    if args.elf:
        report = run(args, args.elf)
    else:
        with ZipFile(ROOT / "dist/octool-linux.zip") as archive:
            report = run(args, ZipPath(archive, "octool-linux/octool"))
    payload = (json.dumps(report, indent=2, ensure_ascii=False) + "\n").encode()
    if args.output:
        args.output.write_bytes(payload)
    else:
        same(payload, args.check.read_bytes(), "saved differential report")
    print(json.dumps(report["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

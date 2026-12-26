#!/usr/bin/env python3
"""Compare fixed x86 menu, host and report observations with the integrated Intel capture decoders.

Link r7-boundary-intel-probe.cpp and cli/json.cpp with -Igui/core and the real
octool_core archive. Run this script with --probe PROBE and --output or --check FILE.
"""
import argparse
from collections import Counter, defaultdict
from copy import deepcopy
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import runpy
import subprocess
from zipfile import ZipFile


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
FIXTURES = ROOT / "analysis/fixtures"
REPORTS = ROOT / "docs/validation"
FIXED = {"elf": "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10",
         "pe": "04a6a6043b9b653737a3e7030ded0cd3f67289575f6959ef8096b0b1a2a1c609"}
ACTIONS = ("actionW790_MB", "actionADL_MB", "actionMemory_Timings", "actionControls")
BOARD = {"w790": "Pro WS W790-ACE", "w890": "Pro WS W890E-SAGE SE", "z790": "ROG MAXIMUS Z790 HERO"}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def compact(obj):
    return json.dumps(obj, sort_keys=True, ensure_ascii=True, separators=(",", ":"), allow_nan=False)


def require(ok, message):
    if not ok:
        raise ValueError(message)


def script(name):
    return runpy.run_path(str(TOOLS / name))


class BytesFile:
    def __init__(self, data):
        self.data = data

    def read_bytes(self):
        return self.data


@dataclass
class Case:
    group: str
    name: str
    op: str
    capture: dict
    want: dict
    absent: tuple
    origin: str


class Suite:
    def __init__(self):
        self.cases = []
        self.fresh = Counter()
        self.archived = {}
        self.sources = {}
        self.witnesses = {}

    def read(self, path):
        data = path.read_bytes().replace(b"\r\n", b"\n")
        self.sources[path.relative_to(ROOT).as_posix()] = sha(data)
        return json.loads(data)

    def fixture(self, name):
        return self.read(FIXTURES / (name + ".json"))

    def sample(self, key, path, coordinate):
        self.archived[key] = {"file": path, "coordinate": coordinate}

    def add(self, group, name, op, capture, want, absent=(), origin="application contract"):
        self.cases.append(Case(group, name, op, capture, want, tuple(absent), origin))

    def board(self, group, name, capture, panel, *, display=None, raw=None, labels=None,
              absent=(), editors=(), order=None, origin="application contract"):
        expected = {"error": 0, "panel": panel, "board": capture["board"], "action": capture["action"],
                    "editors": list(editors)}
        for prefix, values in (("display", display), ("raw", raw), ("label", labels)):
            for key, value in (values or {}).items():
                expected[f"{prefix}/{key}"] = str(value)
        if order is not None:
            expected["control_order"] = list(order)
        self.add(group, name, "B", capture, expected, ["display/" + control for control in absent], origin)

    def rejected(self, group, name, op, capture, error=-22):
        expected = {"error": error}
        if op == "M":
            expected.update(valid=False, snapshot=None, values=0, registers=0)
        else:
            expected.update(control_order=[], editors=[], legacy_edit_count=0, mc_row=-1)
        self.add(group, name, op, capture, expected)


def envelope(board, action, vendor, inputs, **identity):
    return {"schema": 1, "board": board, "action": action, "pci_vendor": vendor, "inputs": inputs, **identity}


def observation(value):
    return {"status": "ok", "captured_le": value.to_bytes(2, "little").hex(), "native_length": None}


def compare_host(suite, register, images):
    # Sweep every ID in the compact range and both sides of each isolated ID.
    devices = sorted(set(range(0xa6ff, 0xa782)) |
                     {x + delta for x in (0x4648, 0x4660, 0x4668) for delta in (-1, 0, 1)} | {0, 0x3258})
    pairs = [(0x8086, d) for d in devices] + [(v, 0xa742) for v in (0x1002, 0x1022, 0x1af4)]
    known = suite.read(REPORTS / "r7-global-registers-rea.json")["original_cases"]["identity"]
    prior = {(int(r["vendor"], 16), int(r["device"], 16)) for r in known}
    results = {}
    instruction_counts = Counter()
    for edition, image in images.items():
        for vendor, device in pairs:
            native = register["identity_case"](image.reader, vendor, device)
            suite.fresh[edition + "/host_identity"] += 1
            instruction_counts[edition] += native["original_instructions"]
            results[edition, vendor, device] = native["selected"]
            args = {"edition": image.reader.name, "host_bridge_vendor": observation(vendor)}
            read_device = "host_bridge_device" in native["consumed"]
            if read_device:
                args["host_bridge_device"] = observation(device)
            cap = envelope("global", "host-bridge-identity", vendor, args)
            suite.board("host identity", f"{edition}-{vendor:04x}-{device:04x}", cap, "Host identity and telemetry",
                        display={"host_bridge_vendor": vendor, "host_bridge_device": device if read_device else "unreported",
                                 "host_bridge_device_status": "ok" if read_device else "not_attempted",
                                 "adl_selected": str(native["selected"]).lower()}, origin="fresh original")
        normal = envelope("global", "host-bridge-identity", 0x8086,
                          {"edition": image.reader.name, "host_bridge_vendor": observation(0x8086)})
        for state, sample in (("not supplied", None), ("short", {"status": "ok", "captured_le": "00", "native_length": 1}),
                              ("pending", {"status": "pending", "captured_le": "", "native_length": None})):
            cap = deepcopy(normal)
            if sample is not None:
                cap["inputs"]["host_bridge_device"] = sample
            suite.board("unobserved identity", edition + " " + state, cap, "Host identity and telemetry",
                        display={"adl_selected": "unreported", "host_bridge_device_status": sample["status"] if sample else "unknown",
                                 "host_bridge_device_complete_ok": "false"}, raw={"adl_selected": ""})
        suite.rejected("incompatible capture", edition + " host identity collision", "B",
                       dict(normal, pci_vendor=0x1022))
    suite.witnesses["host_identity"] = {
        "input_pairs_per_edition": len(pairs), "pairs_absent_from_r7_register_archive": len(set(pairs) - prior),
        "instruction_dispatches": dict(instruction_counts),
        "selected_intel_device_ids": [f"{dev:04x}" for vendor, dev in pairs if results["elf", vendor, dev]],
        "non_intel_device_read": False}
    return results


def menu_case_inputs(profile, edition, action, invocation):
    product, brand = profile["product"], profile["manufacturer"]
    p = {"gnr": profile["gnr"], "nvl": False, "arl": False, "rkl": False, "pci_device": profile["device"],
         "vrm_code": profile["vrm"], "core_count": 32, "hedt_found": False}
    if edition == "pe":
        p.update(windows_admission_block=False, windows_admission_nvl=False)
    return {"edition": "linux" if edition == "elf" else "windows",
            "smbios_type2": {"manufacturer_index": 2, "product_index": 1, "strings": [product, brand]},
            "probes": p, "selected_action": action, "invocation": invocation}


def menu_routes(suite, route, images, observed):
    fixture = route["MENU"]["load_fixture"]()
    for block in fixture["functions"]:
        require(images["elf"].read(block["address"], block["size"]) == bytes.fromhex(block["code_hex"]),
                "Archived Linux menu instructions do not match the original ELF")
    for record in fixture["literals"]:
        require(images["elf"].string(record["address"]) == record["text"], "ELF menu literal differs")
    constructors = route["pe_panel_names"](images["pe"], route["INTEL_CTORS"])
    cases = [("W790", "w790", 0x8086, 0, False),
             ("W890", "w890", 0x8086, 0x3258, True),
             ("Z790", "z790", 0x8086, 0xa700, False),
             ("Z790 with GNR and ADL", "z790", 0x8086, 0xa742, True),
             ("W890 name without GNR", "w890", 0x8086, 0xa77f, False),
             ("Z790 neighboring ID", "z790", 0x8086, 0xa781, False),
             ("W790 isolated ADL ID", "w790", 0x8086, 0x4668, False),
             ("other non-AMD vendor", "w790", 0x1af4, 0xa742, True),
             ("AMD vendor", "w890", 0x1022, 0xa742, True),
             ("ATI vendor", "z790", 0x1002, 0xa742, False),
             ("startup rejects manufacturer", "unlisted system", 0x8086, 0xa742, False)]
    witness = {}
    for ed, img in images.items():
        bindings, _ = route["menus"](img)
        suite.fresh[ed + "/menu_attachment"] += 1
        for name, board, vendor, device, gnr in cases:
            product = BOARD.get(board, board)
            brand = "ASUSTeK COMPUTER INC." if board in BOARD else "Unlisted maker"
            values = dict(product=product, manufacturer=brand, vendor=vendor, device=device, vrm=1, gnr=gnr,
                          adl=observed[ed, vendor, device], cores=32, hedt_bdf=-1, pe_gnr_at_filter=0)
            identity = {f: route["identity_field"](img, brand.encode(), product.encode(), f, True)
                        for f in ("manufacturer", "product")}
            suite.fresh[ed + "/type2_getter"] += 2
            admit = route["gate"](img, fixture, identity["product"], identity["manufacturer"], values["vrm"])
            suite.fresh[ed + "/constructor_admission"] += 1
            visible = route["visibility"](img, bindings, dict(values, accepted=admit["accepted"]))
            suite.fresh[ed + "/constructor_visibility"] += 1
            states = {}
            for action in ACTIONS:
                reachable = visible["actions"][action]["reachable"]
                availability = "reachable" if reachable else "hidden" if admit["accepted"] else "startup rejected"
                start = menu_case_inputs(values, ed, action, "menu")
                del start["invocation"]
                caption = bindings[action]["caption"]
                base = {"normal_menu": availability, "menu_caption": caption, "menu_owner": bindings[action]["menu"],
                        "dmi_product": identity["product"], "dmi_manufacturer": identity["manufacturer"],
                        "admission": "accepted" if admit["accepted"] else "rejected"}
                suite.board("startup action", f"{ed}/{name}/{action}", envelope("global", "startup-menu", vendor, start),
                            "MainWindow", display=base, origin="fresh original")
                # A hidden menu still has a separately invocable native slot. Its result is not menu reachability.
                for invocation in (("menu",) if reachable else ("menu", "slot")):
                    if reachable or invocation == "slot":
                        if ed == "elf":
                            windows = route["elf_intel"](fixture, action, values)
                        else:
                            windows = route["pe_intel"](img, constructors, action, values)["windows"]
                        suite.fresh[ed + "/slot/" + action] += 1
                        boundary = ("unsupported" if not windows else "constructor boundary" if ed == "elf" and
                                    action == "actionControls" else "windows shown")
                    else:
                        windows, boundary = [], "not invoked"
                    display = dict(base, invocation=invocation, slot_boundary=boundary,
                                   window_count=str(len(windows)), menu_action=action)
                    display.update({f"window_{i}": panel for i, panel in enumerate(windows, 1)})
                    cap = envelope("global", "menu-route", vendor, menu_case_inputs(values, ed, action, invocation))
                    suite.board("menu vs slot", f"{ed}/{name}/{action}/{invocation}", cap, "MainWindow",
                                display=display, absent=[f"window_{len(windows)+1}"], origin="fresh original")
                    states[action + "/" + invocation] = [availability, boundary, *windows]
            witness[f"{ed}/{name}"] = states
        base = menu_case_inputs(dict(product=BOARD["z790"], manufacturer="ASUSTeK COMPUTER INC.",
                                      gnr=False, device=0xa700, vrm=1), ed, "actionMemory_Timings", "menu")
        for missing in ("gnr", "pci_device", "nvl"):
            cap = envelope("global", "menu-route", 0x8086, deepcopy(base))
            del cap["inputs"]["probes"][missing]
            suite.board("unobserved route", ed + "/" + missing, cap, "MainWindow",
                        display={"normal_menu": "reachable", "slot_boundary": "missing observation",
                                 "slot_detail": missing, "window_count": "0"}, absent=["window_1"])
    suite.witnesses["menu_profiles"] = witness


def controller_reports(suite, raw_images):
    w790 = script("replay-r7-w790-a.py")
    w890 = suite.read(REPORTS / "r7-w890-a-rea.json")
    board = suite.fixture("r7-w890-a-board-vcore1")
    rail = suite.fixture("r7-w890-a-rail-window")
    reference = w890["board"]["first_normal"]
    require(reference["transactions"] == board["inputs"]["refresh_trace"], "different W890 controller observations")
    w890_labels = dict(reference["observation"]["voltage_labels"])
    site_rows = w890["rail"]["ordered_setter_sites"]
    outputs = w890["rail"]["ordered_setters_by_capture"]["0"]
    combos, edits = {}, {}
    for site, (rail_key, position, value) in zip(site_rows, outputs, strict=True):
        require([site["rail"], site["field_index"]] == [rail_key, position], "W890 widget binding order")
        dest = combos if site["method"] == "setCurrentIndex" else edits
        dest[site["object"]] = str(value)
    normal = w890["rail"]["matched_cases"][0]
    require(normal["outcome"] == "returned" and normal["setter_calls"] == len(outputs) == 42, "W890 complete rail window")
    for label, coordinate in (("W890 board", reference["scenario"]), ("W890 rail", "variant 0, 76 events")):
        suite.sample(label, "docs/validation/r7-w890-a-rea.json", coordinate + ", paired ELF and PE observations")

    rails = ("vcore", "fivra", "faon", "ehv")
    widgets = ("lineEdit", "lineEdit_2", "lineEdit_3", "lineEdit_4")
    first_reply = next(e["bytes"] for e in reference["transactions"] if e["op"] == "read-block")
    for ed in ("elf", "pe"):
        os = "linux" if ed == "elf" else "windows"
        source_build = os + "-1506"
        selected = deepcopy(board)
        selected["inputs"]["original_os"] = os
        suite.board("controller windows", os + " W890 board", selected, "w890_mb",
                    display=dict(w890_labels, qt_setters=reference["observation"]["setter_calls"]),
                    absent=["comboBox", "faon_reply"], origin="archived original")
        selected = deepcopy(rail)
        selected["inputs"]["original_os"] = os
        suite.board("controller windows", os + " W890 rail", selected, "w890_vrm_module",
                    display=dict(edits, rail_published=normal["setter_calls"],
                                 rail_readers_entered=normal["original_readers_entered"]),
                    raw=combos, absent=["label_8", "faon_reply"], origin="archived original")
        image = w790["Image"](BytesFile(raw_images[ed]), FIXED[ed])
        # None is appropriate for this capture: there is no editor text to convert.
        panel = w790["Board"](image, ed, None)
        suite.fresh[ed + "/controller_constructor"] += 2
        for name, replies in (("identical to W890 first reply", [first_reply] * 4),
                              ("independent words", [[33, 104, 131, 48], [34, 103, 133, 80],
                                                     [35, 102, 151, 112], [36, 101, 139, 144]])):
            reads = dict(zip(rails, replies))
            opts = {"readbacks": [bytes(r).hex() for r in replies], "edits": {}}
            slot_results = {}
            for op in ("refresh", "apply"):
                result = panel.run(dict(opts, action=op))
                suite.fresh[ed + "/w790_" + op] += 1
                events = result["events"]
                displayed = [(e[1], e[2]) for e in events if e[0] == "label"]
                finished = [(e[1], e[2]) for e in events if e[0] == "read"]
                require(finished == list(zip(rails, opts["readbacks"])) and len(displayed) == 4,
                        f"{ed} W790 original read identity")
                slot_results[op] = dict(displayed)
                if op == "refresh":
                    for idx, action in ((0, "vcore-fivra-voltage-refresh"), (2, "faon-ehv-voltage-refresh")):
                        args = {"source_build": source_build, "readbacks": {k: reads[k] for k in rails[idx:idx+2]}}
                        cap = envelope("w790", action, 0x8086, args, gnr_sp=False)
                        other = [k for k, _ in displayed if k not in dict(displayed[idx:idx + 2])]
                        suite.board("controller windows", f"{os} {name} {action}", cap, "w790_mb",
                                    display=dict(displayed[idx:idx+2], capture_state="returned"), absent=other,
                                    origin="fresh original")
                else:
                    notices = [e[2] for e in events if e[0] == "notice"]
                    require(len(notices) == 1, "W790 complete no-edit slot reached one notice")
                    args = {"source_build": source_build, "edits": {}, "readbacks": reads}
                    cap = envelope("w790", "mb-voltage-apply", 0x8086, args, gnr_sp=False)
                    suite.board("controller windows", f"{os} {name} four labels", cap, "w790_mb",
                                display=dict(displayed, pushButton=notices[0], capture_state="returned"),
                                raw={key + "_reply": reply for key, reply in finished}, editors=widgets,
                                order=["pushButton", "refresh", *(k + "_reply" for k in rails),
                                       *(k for k, _ in displayed), "capture_state"], origin="fresh original")
                    if name.startswith("identical"):
                        suite.witnesses["same_read_reply_across_windows"] = {
                            "four_bytes": first_reply, "w790": dict(displayed), "w890": w890_labels}
                        partial = deepcopy(cap)
                        partial["inputs"]["prior_labels"] = {k: "old " + k for k, _ in displayed}
                        partial["inputs"]["readbacks"]["faon"] = None
                        suite.board("controller capture state", os + " stops at third read", partial, "w790_mb",
                                    display=dict(partial["inputs"]["prior_labels"], capture_state="awaiting_capture"),
                                    raw={"capture_state": "faon"}, absent=["faon_reply", "ehv_reply"], editors=widgets)
            require(slot_results["refresh"] == slot_results["apply"], "W790 readback projections disagree")

    retained = deepcopy(board)
    retained["inputs"]["refresh_trace"] = board["inputs"]["refresh_trace"][:-1]
    suite.board("controller capture state", "W890 incomplete sixth getter", retained, "w890_mb",
                display=dict(retained["inputs"]["prior_labels"], qt_setters="0"), absent=["comboBox"])
    ordinary = suite.fixture("r7-w790-a-faon-ehv-refresh")
    for cap in (ordinary, board, rail):
        name = cap["board"] + "/" + cap["action"]
        suite.rejected("incompatible capture", name + " reverse GNR", "B", dict(cap, gnr_sp=not cap["gnr_sp"]))
        for vendor in (0x1002, 0x1022):
            suite.rejected("incompatible capture", name + f" AMD {vendor:04x}", "B", dict(cap, pci_vendor=vendor))
        other = "w890" if cap["board"] == "w790" else "w790"
        suite.rejected("incompatible capture", name + " wrong action owner", "B", dict(cap, board=other, gnr_sp=other=="w890"))
        suite.rejected("read-only controls", name, "E", cap)
    # The original W action tests for AMD, whereas this W890 voltage capture binds the Intel controller profile.
    suite.rejected("incompatible capture", "W890 voltage report Intel profile", "B", dict(board, pci_vendor=0x1af4))
    suite.board("controller capture state", "W790 non-AMD selector", dict(ordinary, pci_vendor=0x1af4), "w790_mb",
                display={"capture_state": "returned"})


def public_report(suite, group, name, sample, kind):
    topology = {key: sample[key] for key in ("type_codes", "target_by_ordinal", "group_by_ordinal")}
    args = dict(topology, pci_device=0xa700, hedt_bdf=-1)
    shown = {f"topology_{i}": f"{'P' if t == 64 else 'E'} / group {g} / target {k}"
             for i, (t, g, k) in enumerate(zip(topology["type_codes"], topology["group_by_ordinal"],
                                                topology["target_by_ordinal"], strict=True))}
    if kind == "ratio":
        args["ccp_support"] = sample["ccp_support"]
        events = sample["ratio_events"] + sample["granular_events"]
        for col in ("ratio", "granular"):
            for _, ordinal, _, value in sample[col + "_rows"]:
                shown[f"{col}_{ordinal}"] = format(value, ".6g")
        absent = ["frequency_0"] + ([] if args["ccp_support"] else ["granular_0"])
    else:
        args.update(group_count=sample["group_count"], arl=sample["arl"], first_config_word=sample["first_config_word"],
                    bclk_mhz=sample["bclk"])
        events = sample["original_query_trace"]
        shown.update({f"frequency_{i}": str(v) for i, v in enumerate(sample["formatted_frequency_fields"])})
        absent = ["ratio_0", "granular_0"]
    args["reads"] = [{k: e[k] for k in ("command", "target", "ordinal", "ready_low")} for e in events]
    cap = envelope("z790", "core-" + kind + "-report", 0x8086, args)
    suite.board(group, name, cap, "intel_report", display=shown, absent=absent, origin="fresh original")
    return cap, shown


def core_reports(suite, raw):
    observer = script("replay-r7-z790-a.py")
    image = observer["R5"].Image(BytesFile(raw))
    # Nonmonotonic IDs deliberately differ from their ordinals and the two interleaved groups.
    types, targets = [64, 32, 32, 64], [17, 6, 23, 2]
    for enabled in (False, True):
        result = observer["detail"](image, types, targets, [51, 40, 43, 56],
                                    [0x302, 0x502, 0x104, 0x206], [0x604, 0x203, 0x402, 0x603], enabled, 0)
        suite.fresh["elf/core_ratio_report"] += 1
        ratio, _ = public_report(suite, "per-core projection", f"CCP {enabled}", result, "ratio")
    for groups in (1, 2):
        for arl in (False, True):
            result = observer["table"](image, types, targets, groups, arl, 1, 98.75)
            suite.fresh["elf/core_frequency_table"] += 1
            frequency, shown = public_report(suite, "per-core projection", f"groups {groups} ARL {arl}",
                                             result, "frequency")
    suite.witnesses["core_report"] = {"types": types, "targets_by_ordinal": targets,
                                      "frequency_independent_of_ratio_capture": shown}
    for cap in (ratio, frequency):
        name = cap["action"]
        suite.rejected("read-only controls", name, "E", cap)
        suite.rejected("incompatible capture", name + " memory parser", "M", cap)
        suite.rejected("incompatible capture", name + " AMD", "B", dict(cap, pci_vendor=0x1022))
        for key, value in (("pci_device", 0xa742), ("hedt_bdf", 0)):
            suite.rejected("incompatible capture", name + " " + key, "B", dict(cap, inputs=dict(cap["inputs"], **{key: value})))
        wrong = deepcopy(cap)
        wrong["inputs"]["reads"][0]["target"] = targets[1]
        suite.rejected("incompatible capture", name + " reply from another core", "B", wrong)
    incomplete = deepcopy(frequency)
    incomplete["inputs"]["reads"][0]["ready_low"] = None
    suite.board("per-core capture state", "one missing target reply", incomplete, "intel_report",
                display=dict(shown, frequency_0="unobserved"), absent=["ratio_0"])
    stopped = deepcopy(frequency)
    stopped["inputs"]["reads"] = []
    suite.board("per-core capture state", "ends before first reply", stopped, "intel_report",
                display={"frequency_0": "unobserved", "boundary": "Capture ended at Core0 0x198"},
                absent=["ratio_0", "frequency_1"])
    suite.board("per-core capture state", "full report after missing and rejected inputs", frequency, "intel_report",
                display=shown, absent=["boundary", "ratio_0"], origin="fresh original")


def shared_ec(suite):
    path = "docs/validation/r7-global-ec-rea.json"
    original = suite.read(ROOT / path)["cases"]
    for board, bindings in (
            ("w790", {"pch_1": "label_13", "pch_2": "label_14", "w790_vnn": "label_16", "mc_vccd": "label_12"}),
            ("w890", {"pch_1": "label_14", "pch_2": "label_13", "w890_vnn": "label_16",
                      "cpu_3v3": "label_20", "pch_1v8": "label_22"})):
        native = original[board]["ordinary"]
        suite.sample(board + " EC reads", path, "cases." + board + ".ordinary, paired ELF and PE observations")
        expected = {bindings[k]: str(v) for k, v in native["mV"].items()}
        order = [bindings[k] for k in native["published"]]
        suite.witnesses[board + "_pch"] = {"first_two_reads": [native["transfers"][k][-1] for k in ("pch_1", "pch_2")],
                                           "labels_mV": expected, "publication_order": order}
        for edition in ("linux-1506", "windows-1506"):
            reads = []
            for name, control in bindings.items():
                _, _, _, length, word = native["transfers"][name]
                reads.append({"control": control, "status": [128], "available_data": list(word.to_bytes(length, "little"))})
            prior = {k: "previous " + k for k in bindings.values()}
            args = {"profile": board + "-motherboard-rails", "prior_labels": prior, "source_build": edition, "reads": reads}
            cap = envelope("global", "ec-rail-telemetry", 0x8086, args)
            suite.board("shared EC report", edition + "/" + board, cap, board + "_mb",
                        display=dict(expected, outcome="returned", published_controls=" ".join(order)),
                        origin="archived original")
            if board == "w890":
                dedicated = suite.fixture("r7-w890-b-ec-rails-refresh")
                for named, generic in zip(dedicated["inputs"]["reads"], reads, strict=True):
                    require(named["label"] == generic["control"], "W890 fixed reader identity")
                    named.update(status=generic["status"], data_reg4=generic["available_data"][0])
                dedicated["inputs"].update(source_build=edition, prior_labels=prior)
                suite.board("shared EC report", edition + "/W890 dedicated window", dedicated, "w890_mb",
                            display=expected, origin="archived original")
                suite.rejected("incompatible capture", edition + " dedicated EC wrong GNR", "B", dict(dedicated, gnr_sp=False))


def channel_reports(suite):
    reference = REPORTS / "r6-z790-a-rea.json"
    source = suite.read(reference)
    require(suite.sources[reference.relative_to(ROOT).as_posix()] ==
            "557899eb53cf91a0c23de11320e5249d00fa29e102f1ca8443721ddab61ce81f", "Linux channel archive changed")
    channels, observations = {}, {}
    for record in source["mailbox_layouts"]:
        target = record["target"]
        txs = record["transactions"]
        require(len(txs) == record["formatted_rows"] == 44 and txs[-8]["field"].endswith(" R0"),
                "incomplete archived Linux page")
        channel = txs[-8]["field"].removeprefix("Round Trip Latency ").removesuffix(" R0")
        cap = suite.fixture("r7-z790-c-adl-times-" + channel.lower().replace(" ", "-"))
        observed = [{"label": t["field"], "ready_low": f"0x{int(t['last_reply'],16) & 0xffffffff:08x}"} for t in txs]
        require(cap["inputs"]["refresh"] == {"target": target, "rows": observed}, "page does not match separate successful replies")
        channels[target] = channel
        observations[target] = (cap, txs)
        suite.sample(f"Linux channel {target}", "docs/validation/r6-z790-a-rea.json", f"mailbox_layouts, target {target}")
    require(sorted(channels) == [1, 2, 3, 4], "channel target enumeration")
    for target, (cap, txs) in observations.items():
        def page(name, doc, current, displayed, state):
            shown = {"capture_state": state, "requested_target": channels[current]}
            raw = {"capture_state": len(doc["inputs"]["refresh"]["rows"]), "requested_target": current}
            labels = {}
            order = ["requested_target", "capture_state"]
            if displayed:
                shown["displayed_target"], raw["displayed_target"] = channels[displayed], displayed
                order.append("displayed_target")
                for i, read in enumerate(observations[displayed][1]):
                    key = f"report_row_{i}"
                    order.append(key)
                    labels[key], shown[key] = read["field"], read["formatted"]
                    raw[key] = f"0x{int(read['last_reply'],16) & 0xffffffff:08x}"
            suite.board("channel page", name, doc, "ADL Times", display=shown, raw=raw, labels=labels,
                        order=order, origin="archived original" if state=="published" else "application contract")
        page(f"{channels[target]} published", cap, target, target, "published")
        suite.rejected("wrong decoder", f"{channels[target]} memory importer", "M", cap)
        suite.rejected("read-only controls", channels[target], "E", cap)
        suite.rejected("incompatible capture", f"{channels[target]} AMD", "B", dict(cap, pci_vendor=0x1022))
        suite.rejected("incompatible capture", f"{channels[target]} unknown Windows row formatter", "B",
                       dict(cap, inputs=dict(cap["inputs"], source_build="windows-1506")))
        previous = target % 4 + 1
        for count in (0, 1, 43):
            partial = deepcopy(cap)
            partial["inputs"]["refresh"]["rows"] = partial["inputs"]["refresh"]["rows"][:count]
            page(f"{channels[target]} {count} replies, no previous page", partial, target, None, "pending")
            retained = deepcopy(partial)
            retained["inputs"]["previous"] = observations[previous][0]["inputs"]["refresh"]
            page(f"{channels[target]} {count} replies, previous {channels[previous]}", retained, target, previous, "retained")
        page(f"{channels[target]} republished after partial page", cap, target, target, "published")
    suite.witnesses["archived_channel_targets"] = {str(k): {"channel": v, "published_rows": len(observations[k][1])}
                                                   for k, v in channels.items()}


def memory_contracts(suite):
    source_path = "docs/validation/r7-z790-a-rea.json"
    timing = suite.read(ROOT / source_path)
    native, = [s for s in timing["timing_cases"] if s["case"] == "independent words at every row" and
               s["bank"] == 0 and s["mode"] == "mapped"]
    capture = suite.fixture("r7-z790-a-self-refresh")
    rows = capture["mmio_reads"]
    require(native["tail_dwords"] == [r["raw"] for r in rows[11:]], "MMIO source words do not match")
    suite.sample("Intel memory timing text", source_path, "bank 0, mapped, independent words at every row")
    for count, published in ((26, True), (26, False), (25, False), (11, False), (0, False)):
        cap = dict(capture, mmio_reads=rows[:count], set_text_observed=published)
        want = {"error": 0, "valid": True, "version": 7, "offline": True, "memory/format": capture["format"],
                "memory/controller": 0, "memory/channel": 0, "memory/origin_verified": False,
                "memory/set_text_observed": published, "memory/field_count": 26}
        for field, value in zip(timing["timing_fields"], native["tail_values"], strict=True):
            idx = field["index"]
            want[f"memory/fields/{idx}/name"] = field["name"]
            want[f"memory/fields/{idx}/buffered"] = value if idx < count else None
            want[f"memory/fields/{idx}/display"] = value if published else None
            if published:
                want[f"memory/fields/{idx}/original_line"] = field["name"].ljust(50) + str(value) + "\n"
        suite.add("Intel memory publication", f"received {count} published {published}", "M", cap, want,
                  origin="archived original" if published else "application contract")
    suite.rejected("wrong decoder", "self-refresh in board parser", "B", capture)
    for value in ("8086:a742", "8086:4668", "1022:a700"):
        suite.rejected("incompatible capture", "Intel timing host " + value, "M", dict(capture, host_bridge=value), error=-129)
    suite.rejected("incompatible capture", "incomplete publication", "M",
                   dict(capture, mmio_reads=rows[:-1], set_text_observed=True))

    for name, version, geometry in (
            ("z790-adl-timings-simulated", 1, 2), ("z790-tppd-sources-simulated", 2, None),
            ("z790-adl-mmio-rows-simulated", 3, 4), ("z790-adl-primary-simulated", 4, 4),
            ("z790-adl-reset-rows-simulated", 5, 7), ("r6-z790-refresh-rows", 6, 13)):
        old = suite.fixture(name)
        want = {"error": 0, "valid": True, "offline": True, "version": version, "memory/format": old["format"],
                "memory/origin_verified": False, "memory/host_bridge": old["host_bridge"]}
        if geometry is not None:
            want["memory/field_count"] = geometry
        for op in ("plain", "wrapped decode"):
            packet = old if op == "plain" else {"schema_version": 1, "ok": True, "error": 0,
                                                 "command": "intel-memory-decode", "data": {"memory": old}}
            suite.add("earlier ADL memory formats", name + " " + op, "M", packet, want, origin="legacy fixture")
        suite.rejected("wrong decoder", name, "B", old)
    # Match the independent DDR5 fixture in gui/tests/intel_memory_fixture.h, including its >2^53 values.
    offsets = [0xd800,0xd80c,0xe454,0xe088,0xe000,0xe008,0xe00c,0xe010,0xe014,0xe018,0xe070,
               0xe43c,0xe020,0xe050,0xe438,0xe440,0xe448,0xe4c0,0xe0b8,0xe080,0xe478,0xe428]
    words = [1,0x10001820,3,0x0500000180000068,0x814160500042402a,0x18041820,0x0f0e0d8c,
             0x13121110,0x14248e46,0x17969594,0x9000000022240000,0x08c05dc0,0xf0e0d0c034302c28,
             0x34092c6585a78608,0x426a8713,0x800002ab,0xa000045680049401,0xe290000000001234,
             0xb9355953,0x7bde4812,0xa5a51b4d,0x03020100]
    for version, (nreg, nfields) in enumerate(((12,30),(14,43),(18,57),(19,68),(21,79),(22,83)), 1):
        regs = [{"offset": f"0x{addr:08x}", "raw": f"0x{word:016x}"} for addr, word in zip(offsets[:nreg], words)]
        if version == 1:
            regs[3]["raw"] = "0x0000000180000068"
        for mc, channel in ((0, 0), (1, 1)):
            fmt = "octool-intel-memory-v" + str(version)
            cap = dict(format=fmt, layout="raptor-lake-s-743846-001", controller=mc, channel=channel, registers=regs)
            want = {"error": 0, "valid": True, "offline": True, "version": version, "registers": nreg,
                    "values": nfields, "memory/format": fmt, "memory/controller": mc, "memory/channel": channel,
                    "memory/field_count": nfields, "memory/dram_type": "DDR5", "memory/rank_mask": 3,
                    "memory/origin_verified": False, "memory/atomic_snapshot_guaranteed": False,
                    "memory/registers": regs}
            suite.add("classic memory captures", f"v{version} MC{mc} CH{channel}", "M", cap, want, origin="legacy fixture")


def legacy_boards(suite):
    for name, panel, shown in (
            ("board-w790-loadline-refresh", "w790_mb", {"label_24": "2", "label_25": "1"}),
            ("board-w890-vrm-address-probe", "w890_mb", {"0x78c": "0xa0", "0x78d": "0xb0", "0x78e": "0xb4"}),
            ("r6-z790-ocmb-report", "intel_report", {"ratio": "41.75"})):
        cap = suite.fixture(name)
        suite.board("legacy board captures", name, cap, panel, display=shown, origin="legacy fixture")
        suite.rejected("wrong decoder", name, "M", cap)
        if cap["board"] in ("w790", "w890"):
            suite.board("legacy board captures", name + "/other non-AMD", dict(cap, pci_vendor=0x1af4),
                        panel, display=shown, origin="legacy fixture")


def product_fields(case, record):
    actual = dict(record)
    if case.op == "M":
        data = record["snapshot"]
        if data is not None:
            actual.update({"memory/" + k: v for k, v in data.items() if k != "fields"})
            actual["memory/field_count"] = len(data["fields"])
            for idx, field in enumerate(data["fields"]):
                actual.update({f"memory/fields/{idx}/{k}": v for k, v in field.items()})
    else:
        actual["control_order"] = [f[0] for f in record["fields"]]
        actual["editors"] = [e[0] for e in record["editors"]]
        for name, label, raw, shown, visible in record["fields"]:
            actual.update({f"display/{name}": shown, f"label/{name}": label, f"raw/{name}": raw,
                           f"visible/{name}": visible})
    return actual


def compare(suite, probe):
    names = {(case.group, case.name) for case in suite.cases}
    require(len(names) == len(suite.cases), "duplicate case name")
    lines = [c.op + "\t" + compact(c.capture) for c in suite.cases]
    run = subprocess.run([str(probe.resolve())], input=("\n".join(lines) + "\n").encode(),
                         capture_output=True, timeout=120, check=True)
    outputs = run.stdout.splitlines()
    require(len(outputs) == len(lines), "probe returned an incomplete batch")
    groups, assertions, origins, entries = defaultdict(Counter), Counter(), Counter(), Counter()
    digests = defaultdict(list)
    for case, data in zip(suite.cases, outputs, strict=True):
        output = json.loads(data)
        actual = product_fields(case, output)
        extra = {k.replace("display/", "visible/", 1): True for k in case.want if k.startswith("display/report_row_")}
        expected = {**case.want, **extra}
        for key, want in expected.items():
            if key not in actual or actual[key] != want:
                raise ValueError(f"{case.group}/{case.name}/{key}: wanted {want!r}, "
                                 f"got {actual.get(key, '<absent>')!r}. {output['detail']}")
        for key in case.absent:
            require(key not in actual, f"{case.group}/{case.name}: unexpected {key}")
        groups[case.group]["invocations"] += 1
        groups[case.group]["assertions"] += len(expected) + len(case.absent)
        groups[case.group]["expected_rejections"] += int(case.want["error"] != 0)
        assertions["field_equality"] += len(expected)
        assertions["field_absence"] += len(case.absent)
        origins[case.origin] += 1
        entries[{"B": "decodeBoardPanelCapture", "M": "parseIntelMemoryCapture", "E": "simulateBoardPanelEdit"}[case.op]] += 1
        measured = {k: actual[k] for k in expected}
        digests[case.group].append([case.name, case.op, sha(compact(case.capture).encode()),
                                    sha(compact([measured, case.absent]).encode())])
    for group in groups:
        groups[group]["case_and_field_values_sha256"] = sha(compact(digests[group]).encode())
    return {"groups": dict(groups), "assertions": dict(assertions), "basis_of_cpp_expectation": dict(origins),
            "public_entries": dict(entries), "unique_public_inputs": len(set(lines)), "probe_subprocesses": 1}


def source_windows(images, route, register, suite):
    anchors = {}
    publication = suite.read(REPORTS / "r7-route-rea.json")
    for ed, img in images.items():
        name = "windows" if ed == "pe" else "elf"
        slot_starts = (0xbe5960,0xbdc040,0xbe0900,0xbddae0) if ed == "pe" else (0x8f0120,0x8e6550,0x8ebd10,0x8ec1e0)
        auth = (0x433fb0,0x434636) if ed == "pe" else None
        if auth is None:
            f, = [f for f in route["MENU"]["load_fixture"]()["functions"] if f["symbol"] == "_Z10is_it_asusv"]
            auth = (f["address"], f["address"] + f["size"])
        coord = {**{act: (a, a + 32) for act, a in zip(ACTIONS, slot_starts)},
                 "identity": register["IDENTITY"][name][:2], "constructor_admission": auth,
                 "action_attachment": route["CONFIG"][ed]["attach"], "constructor_visibility": route["CONFIG"][ed]["init"]}
        publish, = [r for r in publication[name]["observations"] if r["name"] == "z790_memory_report_publish"]
        addr = int(publish["address"], 16) - img.reader.base
        require(img.read(addr, 16) == bytes.fromhex(publish["bytes"]), "channel publication window differs")
        coord["channel_text_publication"] = (addr, addr + 16)
        coord["w790_mb_refresh"] = (0xd5b990,0xd5beb6) if ed == "pe" else (0xa2c390,0xa2ccd9)
        if ed == "elf":
            coord.update(core_ratio_report=(0x263f02,0x264140), core_frequency_report=(0x3251f8,0x3253e1))
        anchors[ed] = {symbol: {"rva": hex(start), "size": end-start,
                                "sha256": sha(img.read(start, end-start))} for symbol, (start, end) in coord.items()}
    return anchors


def collect(args):
    require(__debug__, "The native observers need enabled Python assertions")
    if args.elf:
        elf = args.elf.read_bytes()
    else:
        with ZipFile(args.linux_zip) as archive:
            elf = archive.read("octool-linux/octool")
    raw = {"elf": elf, "pe": args.windows.read_bytes()}
    require({ed: sha(data) for ed, data in raw.items()} == FIXED, "original OCTool 1.5.06 bytes changed")
    route = script("replay-r7-global-route.py")
    register = script("replay-r7-global-registers.py")
    images = {ed: route["Image"](ed, data) for ed, data in raw.items()}
    suite = Suite()
    observed = compare_host(suite, register, images)
    menu_routes(suite, route, images, observed)
    controller_reports(suite, raw)
    shared_ec(suite)
    core_reports(suite, elf)
    channel_reports(suite)
    memory_contracts(suite)
    legacy_boards(suite)
    results = compare(suite, args.probe)
    anchors = source_windows(images, route, register, suite)
    return {
        "schema": "octool.r7.intel-cross-boundary.v1", "baseline": "ef0846966ca380b03d87546c1da618b506dde429",
        "status": "passed", "counts": {"fresh_original_calls": sum(suite.fresh.values()),
                                         "archived_original_samples": len(suite.archived),
                                         "public_core_invocations": len(suite.cases),
                                         "field_assertions": sum(results["assertions"].values()),
                                         "static_original_windows": sum(map(len, anchors.values())),
                                         "physical_hardware_accesses": 0, "native_original_process_runs": 0},
        "original_sha256": FIXED, "original_windows": anchors, "fresh_original_by_entry": dict(suite.fresh),
        "archived_samples": suite.archived, "comparisons": results, "witnesses": suite.witnesses,
        "reference_sha256_lf": suite.sources,
        "method": [
            "Each fresh entry counts one executed original selector, getter, constructor, Qt attachment/filter, "
            "explicit slot or complete report scenario. Nested helper calls are not also counted. "
            "The host predicate instruction count comes from the two executing application consumers.",
            "The original host-identity verdict feeds the PE timing/controls callback. The ELF menu executes "
            "its pinned PCI predicates. Baseboard getter results feed admission and the constructor filter. "
            "Qt and ordinary device observations are in-memory inputs. The PE startup GNR filter latch was zero.",
            "The archived count is by distinct source scenario. Paired ELF/PE observations are counted once. "
            "Finite missing read, prior state, wrong envelope and read-only checks exercise the new C++ parser only.",
            "One repeated-use C++ process handles all captures. Per-group digests cover case names, public input "
            "bytes and actual asserted values. Empty fields, absent controls and action ownership are compared.",
            "The six classic memory schema fixtures and six older ADL format fixtures are application compatibility "
            "checks. Full, absent and incomplete memory publication and separate board pages use separate entries."],
        "limits": [
            "The four archived ADL Times pages and the fresh per-core report projections have Linux observations. "
            "PE row-level formatter parity remains unresolved. Native setter sites in both editions are byte-checked.",
            "The original normal workstation menu accepts non-AMD vendors. Individual offline schemas can require "
            "a narrower Intel or 8086:A700 identity. A window result alone cannot authorize a capture.",
            "The controller read replies are fixed offline observations. Electrical accuracy, physical write/readback, "
            "USB transport and live host acquisition were outside this comparison. The private numeric ADL editor was excluded."],
        "reproduce": {"probe_sources": ["analysis/tools/r7-boundary-intel-probe.cpp", "cli/json.cpp"],
                      "link": "C++11, -Igui/core and the integrated liboctool_core.a",
                      "check": "python -B analysis/tools/check-r7-boundary-intel.py --probe PROBE --check docs/validation/r7-boundary-intel.json",
                      "original_inputs": ["dist/octool-linux.zip::octool-linux/octool", "../octool-windows/Tool.exe"]}
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    parser.add_argument("--elf", type=Path, help="extracted fixed ELF (optional)")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    result = collect(args)
    data = (json.dumps(result, indent=2, ensure_ascii=True, sort_keys=True) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(data)
    else:
        require(args.check.read_bytes().replace(b"\r\n", b"\n") == data, "Intel boundary report differs")
    print(json.dumps(result["counts"], sort_keys=True), sha(data))


if __name__ == "__main__":
    main()

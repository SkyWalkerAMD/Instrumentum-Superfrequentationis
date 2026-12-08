#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare four offline W790 C++ decoders with fixed replay observations and finite state cases."""

import argparse
from collections import Counter, defaultdict
from copy import deepcopy
from decimal import Decimal, ROUND_HALF_UP
from fractions import Fraction
import hashlib
from itertools import product
import json
from pathlib import Path
import re
import runpy
import struct
import subprocess


ROOT = Path(__file__).resolve().parents[2]
REPORT = ROOT / "docs/validation"
BUILDS = ("linux-1506", "windows-1506")
RAILS = {"a": ("faon", "ehv"), "b": ("vcore", "fivra")}
EDITORS = {"a": ("lineEdit_3", "lineEdit_4"), "b": ("lineEdit", "lineEdit_2"), "d": ("d1_5", "d1_6")}
LABELS = {"a": ("label_10", "label_11"), "b": ("label_8", "label_9")}
ACTIONS = {"a": "faon-ehv-voltage", "b": "vcore-fivra-voltage", "d": "mb-bclk"}
CHIPS = ("vrm152c", "vrm1528")
ROWS = ("vcore", "fivra", "faon", "ehv")
WIDGETS = (("lineEdit", "lineEdit_2"), ("lineEdit_4", "lineEdit_5"),
           ("lineEdit_10", "lineEdit_11"), ("lineEdit_7", "lineEdit_8"))
LIMITS = ("vmin", "vmax")
CLOCKS = ("CLK1", "CLK0")
PREVIOUS = ("last first", "last second")


def packed(value):
    return json.dumps(value, ensure_ascii=True, sort_keys=True, separators=(",", ":"))


def sha(value):
    return hashlib.sha256(value).hexdigest()


def capture(track, operation, build, **inputs):
    action = "vrm-voltage-startup" if track == "c" else ACTIONS[track] + "-" + operation
    return {"schema": 1, "board": "w790", "pci_vendor": 0x8086, "gnr_sp": False,
            "action": action, "inputs": {"source_build": build, **inputs}}


def paired(names, values):
    return dict(zip(names, values, strict=True))


def reply(code, header):
    return [header, 255 - header, code % 256, (code // 256) + (header % 16) * 16]


def voltage_expected(track, reads, prior):
    labels, rails = LABELS[track], RAILS[track]
    fields, absent = {}, []
    for index, reading in enumerate(reads):
        if reading is None:
            fields["capture_state"] = (rails[index], "awaiting_capture")
            for label in labels:
                if prior.get(label) is not None:
                    fields[label] = ("" if track == "a" else "Previous display", prior[label])
                elif track == "a":
                    absent.append(label)
                else:
                    fields[label] = ("Previous display", "Not captured")
            if track == "a":
                absent.extend(rail + "_reply" for rail in rails[index:])
            else:
                fields["vcore_fivra_ec_gate"] = (None, "0")
            break
        code = int.from_bytes(bytes(reading[2:]), "little") % 4096
        if track == "a":
            fields[rails[index] + "_reply"] = (bytes(reading).hex(), str(code))
    else:
        for i, reading in enumerate(reads):
            code = int.from_bytes(bytes(reading[2:]), "little") % 4096
            step = 5 if rails[i] == "faon" else 10
            millivolts = (49 + code) * step if code else 0
            fields[labels[i]] = (str(code) if track == "a" else bytes(reading).hex(), str(millivolts))
        fields["capture_state"] = ("w790_mb::refresh" if track == "a" else labels[-1], "returned")
        if track == "b":
            fields["vcore_fivra_ec_gate"] = (None, "2")
    return {"fields": fields, "absent": absent, "edits": {}}


def voltage_cases(track, build, add):
    rails, labels, editors = RAILS[track], LABELS[track], EDITORS[track]
    span = (0, 1, 2, 127, 255, 256, 2048, 4095)
    for i, j in product(range(len(span)), repeat=2):
        for header in (0, 251) if i == j else (53,):
            reads = [reply(span[i], header), reply(span[j], 255 - header)]
            data = capture(track, "refresh", build, readbacks=paired(rails, reads))
            want = voltage_expected(track, reads, {})
            want["order"] = ([rail + "_reply" for rail in rails] + list(labels) if track == "a" else list(labels))
            add("readback_grid", f"{i}-{j}-{header}", data, want)

    priors = [{}, paired(labels, PREVIOUS)]
    if track == "b":
        priors += [{labels[1]: PREVIOUS[1]}]
    for mask, prior, op in product(range(4), priors, ("refresh", "apply")):
        reads = [reply(145, 121) if mask & 1 else None, reply(131, 86) if mask & 2 else None]
        data = capture(track, op, build, readbacks=paired(rails, reads))
        if prior:
            data["inputs"]["prior_labels"] = prior
        want = voltage_expected(track, reads, prior)
        if op == "apply":
            data["inputs"]["edits"] = {}
            want["edits"] = paired(editors, ("", ""))
            want["fields"]["pushButton"] = (None, "Applied!")
        else:
            want["absent"].append("pushButton")
        add("atomic_labels", f"{mask}-prior{len(prior)}-{op}", data, want)

    # Hand-calculated plateau values and caller-only handoffs. This table
    # sends no out-of-range argument to a voltage writer.
    if track == "a":
        table = [(("950", "1700"), ((950, 141), (1700, 121))),
                 ((" +01004 ", "1809"), ((1004, 151), (1809, 131))),
                 (("1005", "1810"), ((1005, 152), (1810, 132))),
                 (("1100", "1900"), ((1100, 171), (1900, 141))),
                 (("", "2801"), (None, (2800 if build == BUILDS[1] else 2801, None)))]
        upper = 1800
    else:
        table = [(("1700", "1900"), ((1700, 121), (1900, 141))),
                 ((" +01809 ", "1809"), ((1809, 131), (1809, 131))),
                 (("1810", "1810"), ((1810, 132), (1810, 132))),
                 (("", "2801"), (None, (2800 if build == BUILDS[1] else 2801, None)))]
        upper = 2800
    table += [((s, ""), ((n, None), None)) for s, n in (
        ("text", 0), ("-1", 0), ("4294967295", upper if build == BUILDS[1] else 4294967295),
        ("4294967296", 0))]
    for index, (values, effects) in enumerate(table):
        reads = [reply(145, 83), reply(131, 97)]
        prior = paired(labels, PREVIOUS)
        edits = paired(editors, values)
        form = {editors[0]: "overridden", editors[1]: values[1]}
        data = capture(track, "apply", build, readbacks=paired(rails, reads), prior_labels=prior, edits=form)
        overrides = {editors[0]: values[0]}
        want = voltage_expected(track, reads, prior)
        want["edits"] = edits
        handoff = next((i for i, effect in enumerate(effects) if effect and effect[1] is None), None)
        if handoff is not None:
            want["fields"] = {"capture_state": (editors[handoff], "caller_handoff")}
            for label in labels:
                want["fields"][label] = (None, prior[label])
            want["absent"] += ["pushButton", "refresh", "vcore_fivra_ec_gate"]
        else:
            want["fields"]["pushButton"] = (None, "Applied!")
        for i, effect in enumerate(effects):
            grid = rails[i] + ("_grid_index" if track == "a" else "_write_grid")
            if effect is None or (handoff is not None and i > handoff):
                want["absent"] += [editors[i], grid]
                continue
            n, code = effect
            want["fields"][editors[i]] = (values[i], str(n))
            if code is None:
                want["absent"].append(grid)
            else:
                want["fields"][grid] = (str(n) if track == "a" else None, str(code))
        add("edit_conversion", str(index), data, want, overrides)


def startup(build, modes, accepted, initial, busy, words):
    devices = {chip: {"vout_mode_by_page": list(modes[i]), "initial_page": initial[i],
                      "select_zero_accepted": accepted[i], "busy_before_ready": busy[i]}
               for i, chip in enumerate(CHIPS)}
    data = capture("c", "startup", build, devices=devices)
    if words is not None:
        data["inputs"]["first_refresh_words"] = {row: paired(LIMITS, pair) for row, pair in zip(ROWS, words, strict=True)}
    return data


def startup_expected(modes, accepted, initial, busy, words):
    fields, selected = {}, []
    for i, chip in enumerate(CHIPS):
        page = 0 if accepted[i] else initial[i]
        mode = modes[i][page]
        fields[chip + "_mode_page"] = ("accepted" if accepted[i] else "refused", str(page))
        fields[chip + "_mode_polls"] = (str(busy[i]), str(busy[i] + 1))
        if mode is None:
            fields["capture_state"] = (chip + "/page" + str(page), "waiting-mode")
            absent = ["first_refresh", "vcore_vmin_readback", "lineEdit", chip + "_mode_exponent"]
            if i == 0:
                absent.append(CHIPS[1] + "_mode_page")
            return {"fields": fields, "absent": absent, "edits": {}, "order": list(fields)}
        selected.append(mode)
        fields[chip + "_mode_format"] = (str(mode), str(mode // 32))
        fields[chip + "_mode_exponent"] = (str(mode), str(mode % 32 - 32))
    fields["first_refresh"] = (None, "First refresh")
    measured = {}
    for i, row in enumerate(ROWS):
        divisor = 2 ** (32 - selected[i // 2] % 32)
        for j, quantity in enumerate(LIMITS):
            word = words[i][j]
            exact = Fraction(word * 1000, divisor)
            mv = struct.unpack("!f", struct.pack("!f", float(exact)))[0]
            measured[i, j] = mv
            fields[row + "_" + quantity + "_readback"] = (str(word), mv)
            source_row = i % 2
            fields[WIDGETS[i][j]] = (str(words[source_row][j]), str(int(measured[source_row, j])))
    fields["capture_state"] = ("w790_vrm_module::refresh", "returned")
    return {"fields": fields, "edits": {}, "order": ["vrm152c_mode_exponent", "vrm1528_mode_exponent",
            "first_refresh", "fivra_vmax_readback", "lineEdit", "faon_vmin_readback", "lineEdit_10", "capture_state"]}


def startup_cases(build, add):
    words = ((65535, 65534), (1, 3), (235, 8001), (0, 45009))
    for accepted in product((False, True), repeat=2):
        for initial in product((0, 1), repeat=2):
            for index, modes in enumerate((((0, 255), (231, 29)), ((31, None), (None, 24)),
                                           ((None, 23), (27, None)), ((24, 22), (23, 25)))):
                busy = (4294967295, 3) if initial[0] else (1, 0)
                name = "".join(str(int(v)) for v in accepted + initial) + "-" + str(index)
                add("retained_mode", name, startup(build, modes, accepted, initial, busy, words),
                    startup_expected(modes, accepted, initial, busy, words))
    for index, (be, bc) in enumerate(((0, 0), (31, 255), (127, 15), (248, 23), (24, 247), (255, 254))):
        modes = ((be, None), (bc, None))
        add("voltage_float32", str(index), startup(build, modes, (True, True), (1, 1), (0, 0), words),
            startup_expected(modes, (True, True), (1, 1), (0, 0), words))
    modes = ((24, 25), (None, 28))
    add("retained_mode", "pending-without-words", startup(build, modes, (True, True), (0, 1), (2, 0), None),
        startup_expected(modes, (True, True), (0, 1), (2, 0), None))


def divider_bytes(sample):
    return list(int(sample["fraction_word"], 16).to_bytes(4, "big")) + [sample["integer"]]


def clock_frequency(raw):
    denominator = raw[4] * 2**28 + int.from_bytes(bytes(raw[:4]), "big")
    return float(Fraction(10000 * 2**28, denominator)) if denominator else float("inf")


def clock_text(mhz):
    if mhz == float("inf"):
        return "inf"
    number = Decimal.from_float(mhz)
    rounded = number.quantize(Decimal(10) ** (number.adjusted() - 5), rounding=ROUND_HALF_UP)
    text = format(rounded, "f")
    return text.rstrip("0").rstrip(".") if "." in text else text


def clock_refresh(reads, form, trace):
    fields, events = {}, [["refresh"]]
    missing = None
    for i, reading in enumerate(reads):
        edit = EDITORS["d"][i]
        if reading is None and missing is None:
            missing = i
            events.append(["await_capture", CLOCKS[i]])
        if missing is None:
            mhz = clock_frequency(reading)
            display = clock_text(mhz)
            fields[edit] = (mhz, display)
            events.extend([["read_mhz", CLOCKS[i], mhz], ["format_g6", mhz, display], ["publish", edit, display]])
        else:
            fields[edit] = ("Previous edit", form[i])
    fields["capture_state"] = (CLOCKS[missing], "awaiting_capture") if missing is not None else ("d1_6", "returned")
    return {"fields": fields, "edits": {}, "d_trace": events if trace else []}


def clock_cases(build, add, source):
    for sample_name, sample in source["samples"].items():
        for mask, trace in product(range(4), (False, True)):
            reads = [divider_bytes(sample[clock]) if mask & (1 << i) else None for i, clock in enumerate(CLOCKS)]
            form = ("retained clock 1", "retained clock 0")
            data = capture("d", "refresh", build, fd1=reads[0], fd0=reads[1], edits=paired(EDITORS["d"], form))
            if trace:
                data["inputs"]["include_trace"] = True
            add("partial_clock_refresh", f"{sample_name}-{mask}-{trace}", data, clock_refresh(reads, form, trace))

    # Current frequency is exactly 100 MHz. The first lane skips equality
    # and steps in both directions. The second steps only on a rise.
    nominal = [0, 0, 0, 0, 100]
    up = [100.0, 100.0 + .1, (100.0 + .1) + .1, 100.25]
    down = [100.0, 100.0 - .1, (100.0 - .1) - .1, 99.75]
    lane1 = {"99.75": down, "100": [], "100.25": up}
    lane0 = {"": [], "99.75": [99.75], "100": [100.0], "100.25": up}
    for first, second in product(lane1, lane0):
        clocks = paired(EDITORS["d"], (first, second))
        data = capture("d", "apply", build, fd1=nominal, fd0=nominal, edits={**clocks, "d1_6": "overridden"})
        requests = (lane1[first], lane0[second])
        delays = sum(max(0, len(values) - 1) for values in requests)
        want = {"fields": {"capture_state": ("pushButton_7", "returned"), "bclk_delay_us": (None, str(10000 * delays)),
                           **{k: ("Previous edit", v) for k, v in clocks.items()}},
                "edits": clocks, "requests": requests, "d_trace": []}
        add("clock_requests", first + "-" + second, data, want, {"d1_6": second})
    for missing in (0, 1):
        reads = [nominal, nominal]
        reads[missing] = None
        clocks = paired(EDITORS["d"], ("100", "deferred"))
        data = capture("d", "apply", build, fd1=reads[0], fd0=reads[1], edits=clocks)
        add("clock_requests", "deferred-" + str(missing), data,
            {"edits": clocks, "requests": ([], []), "fields": {"capture_state": (CLOCKS[missing], "awaiting_capture"),
             "bclk_delay_us": (None, "0"), "d1_5": ("Previous edit", "100"), "d1_6": ("Previous edit", "deferred")}})


def original_cases(track, build, add, report):
    """Only archived fixed inputs with a stored observable, never an original execution here."""
    if track == "a":
        for case in report["cases"]:
            source = case["input"]
            if source["name"] not in ("apply-both-rounded", "apply-same-edit-changed-replies", "refresh-cross-byte", "refresh-zero-faon"):
                continue
            reads = [list(bytes.fromhex(x)) for x in source["readbacks"][-2:]]
            data = capture(track, source["action"], build, readbacks=paired(RAILS[track], reads))
            obs = case["observed_both_abis"]
            fields = {row[1]: (None, row[2]) for row in obs["events"] if row[0] == "label" and row[1] in LABELS[track]}
            edits = {}
            if source["action"] == "apply":
                data["inputs"]["edits"] = source["edits"]
                edits = {name: source["edits"].get(name, "") for name in EDITORS[track]}
                fields.update({rail + "_grid_index": (None, str(n)) for rail, n in obs["pre_transport_grid_indices"].items()})
            add("fixed_observation", source["name"], data, {"fields": fields, "edits": edits})
    elif track == "b":
        for index in (0, 2, 27, 58, 59):
            case = report["cases"][index]
            source, obs = case["input"], case["paired_observation"]
            reads = [list(bytes.fromhex(x)) for x in source["reply_hex"]]
            if "stop_before_reply" in source:
                reads[source["stop_before_reply"]] = None
            data = capture(track, source["action"], build, readbacks=paired(RAILS[track], reads),
                           prior_labels=paired(LABELS[track], ("previous VCore", "previous FIVRA")), include_trace=True)
            edits = {}
            if source["action"] == "apply":
                edits = paired(EDITORS[track], source["edits"])
                data["inputs"]["edits"] = edits
            fields = {k: (None, v) for k, v in paired(LABELS[track], obs["labels"]).items()}
            fields["capture_state"] = (None, obs["state"])
            fields["vcore_fivra_ec_gate"] = (None, str(obs["ec_gate"]))
            add("fixed_observation", str(index), data, {"fields": fields, "edits": edits, "b_trace": obs["events"]})
    elif track == "c":
        for case in report["cases"][:3]:
            source, obs = case["input"], case["observation"]
            data = startup(build, source["mode_by_chip_and_page"], source["constructor_page_accepted"],
                           source["initial_page"], source["busy_before_ready"], source["voltage_words"])
            fields = {}
            for addr, page, command, word, mv in obs["physical_device_page_command_word_mV"]:
                row = ROWS[page + (0 if addr == 190 else 2)]
                fields[row + "_" + {0x2b: "vmin", 0x24: "vmax"}[command] + "_readback"] = (str(word), mv)
            fields.update({name: (None, value) for name, value in obs["voltage_edits"].items()})
            fields["capture_state"] = (None, obs["outcome"])
            add("fixed_observation", source["name"], data, {"fields": fields, "edits": {}})
    else:
        for case in report["cases"]:
            if case["id"] not in ("nominal-100-100", "explicit-refresh-both", "refresh-then-apply-rounded-edits"):
                continue
            form = paired(EDITORS[track], case["edits"])
            records = report["paired_witness_traces"][case["id"]]
            for step, ((op, name), obs) in enumerate(zip(case["actions"], records, strict=True)):
                reads = [divider_bytes(report["samples"][name][key]) for key in CLOCKS]
                data = capture(track, op, build, fd1=reads[0], fd0=reads[1], edits=form, include_trace=True)
                fields = {k: (None, v) for k, v in obs["form_on_return"].items()}
                add("fixed_observation", case["id"] + "/" + str(step), data,
                    {"fields": fields, "edits": form if op == "apply" else {}, "d_trace": obs["events"]})
                form = obs["form_on_return"]


def set_value(root, path, value):
    for key in path[:-1]:
        root = root[key]
    root[path[-1]] = value


def boundary_cases(track, build, add, public):
    if track in RAILS:
        rails = RAILS[track]
        reads = [reply(145, 83), reply(131, 97)]
        normal = capture(track, "refresh", build, readbacks=paired(rails, reads))
        want = voltage_expected(track, reads, {})
        scalar_fields = [(("readbacks", rail, pos), 255) for rail in rails for pos in range(4)]
    elif track == "c":
        words = ((256, 310), (33, 298), (232, 477), (75, 901))
        modes = ((24, 21), (23, 28))
        normal = startup(build, modes, (True, True), (1, 1), (2, 0), words)
        want = startup_expected(modes, (True, True), (1, 1), (2, 0), words)
        scalar_fields = []
        for chip in CHIPS:
            scalar_fields += [(("devices", chip, "initial_page"), 1), (("devices", chip, "busy_before_ready"), 4294967295)]
            scalar_fields += [(("devices", chip, "vout_mode_by_page", i), 255) for i in range(2)]
        scalar_fields += [(("first_refresh_words", rail, limit), 65535) for rail in ROWS for limit in LIMITS]
    else:
        reads = [[0, 0, 0, 0, 100], [12, 0, 0, 0, 99]]
        normal = capture(track, "refresh", build, fd1=reads[0], fd0=reads[1])
        want = clock_refresh(reads, ("Not captured", "Not captured"), False)
        scalar_fields = [((clock, pos), 255) for clock in ("fd1", "fd0") for pos in range(5)]
    add("reimport", "before", normal, want)

    def negative(name, path, v, group="invalid_option"):
        bad = deepcopy(normal)
        set_value(bad, path, v)
        add(group, name, bad, None)

    for path, limit in scalar_fields:
        name = ".".join(str(x) for x in path)
        for tag, bad in (("one-over", limit + 1), ("negative", -1), ("boolean", True), ("string", str(limit)),
                         ("fraction", "@number(" + str(limit) + ".0000000000000001)")):
            negative(name + "/" + tag, ("inputs",) + path, bad, "scalar_reject")
        # An integral decimal/exponent spelling of the same in-range value
        # must produce exactly the same projected results as the original case.
        good = deepcopy(normal)
        value = normal["inputs"]
        for key in path:
            value = value[key]
        set_value(good["inputs"], path, "@number(" + str(value) + "0e-1)" if value else "@number(0.000e5)")
        add("scalar_accept", name, good, want)

    negative("build-type", ("inputs", "source_build"), True)
    negative("unknown-build", ("inputs", "source_build"), "test-build")
    negative("unknown-input", ("inputs", "unrelated_option"), 1)
    negative("unknown-action", ("action",), "unrelated-w790-view", "action_isolation")
    for board, identity in (
            ("w890", {"pci_vendor": 0x8086, "gnr_sp": True}), ("z790", {"pci_vendor": 0x8086}),
            ("wrx90e", {"pci_vendor": 0x1022, "dmi_product": "Pro WS WRX90E-SAGE SE"}),
            ("tr5", {"pci_vendor": 0x1022, "dmi_product": "Pro WS trx50-SAGE WIFI"}),
            ("x870e", {"pci_vendor": 0x1022, "dmi_product": "ProArt X870E-CREATOR WIFI"})):
        foreign = {**normal, "board": board, **identity}
        add("board_isolation", board, foreign, None)
    if public:
        negative("incorrect-gnr", ("gnr_sp",), True, "board_isolation")
        negative("AMD-vendor", ("pci_vendor",), 0x1022, "board_isolation")
    add("invalid_option", "readonly-override", normal, None, {})
    if track in RAILS:
        for rail in RAILS[track]:
            for length in (0, 1, 2, 3, 5):
                negative(rail + "-length-" + str(length), ("inputs", "readbacks", rail), [1] * length)
        negative("numeric-prior", ("inputs", "prior_labels"), {LABELS[track][0]: False})
        negative("foreign-prior", ("inputs", "prior_labels"), {"label_99": "retained"})
        if track == "a":
            negative("incomplete-prior-pair", ("inputs", "prior_labels"), {LABELS[track][0]: "previous FAON"})
        else:
            good = deepcopy(normal)
            good["inputs"]["readbacks"][RAILS[track][0]] = None
            good["inputs"]["prior_labels"] = {}
            add("atomic_labels", "explicit-empty-prior", good, voltage_expected(track, [None, reads[1]], {}))
        apply = deepcopy(normal)
        apply["action"] = ACTIONS[track] + "-apply"
        add("invalid_option", "missing-apply-edits", apply, None)
        apply["inputs"]["edits"] = {}
        add("invalid_option", "unknown-apply-override", apply, None, {"lineEdit_99": "1800"})
        apply["inputs"]["edits"] = {EDITORS[track][0]: 1800}
        add("invalid_option", "numeric-editor", apply, None)
        if track == "b":
            for bad in ("true", 0, None):
                negative("trace-" + str(bad), ("inputs", "include_trace"), bad)
            good = deepcopy(normal)
            good["inputs"]["include_trace"] = False
            add("trace_switch", "false", good, {**want, "absent": ["vcore_fivra_trace"]})
    elif track == "c":
        for chip in CHIPS:
            for v in ("true", 1, None):
                negative(chip + "-select-" + str(v), ("inputs", "devices", chip, "select_zero_accepted"), v)
            for values in ([], [24], [24, 28, 30]):
                negative(chip + "-pages-" + str(len(values)), ("inputs", "devices", chip, "vout_mode_by_page"), values)
        bad = deepcopy(normal)
        del bad["inputs"]["first_refresh_words"]
        add("invalid_option", "returned-without-words", bad, None)
    else:
        for name in ("fd1", "fd0"):
            for length in (0, 1, 2, 3, 4, 6):
                negative(name + "-length-" + str(length), ("inputs", name), [1] * length)
            zero = deepcopy(normal)
            zero["inputs"][name] = [0] * 5
            clock_reads = [zero["inputs"][key] for key in ("fd1", "fd0")]
            add("clock_zero_divider", name + "-refresh", zero,
                clock_refresh(clock_reads, ("Not captured", "Not captured"), False))
            zero["action"] = "mb-bclk-apply"
            zero["inputs"]["edits"] = paired(EDITORS[track], ("100", "100"))
            add("clock_zero_divider", name + "-active", zero, None)
            if name == "fd0":
                zero["inputs"]["edits"]["d1_6"] = ""
                add("clock_zero_divider", name + "-inactive", zero, {"edits": zero["inputs"]["edits"],
                    "requests": ([], []), "fields": {"capture_state": ("pushButton_7", "returned"),
                    "d1_5": ("Previous edit", "100"), "d1_6": ("Previous edit", ""), "bclk_delay_us": (None, "0")}})
        for v in (0, "true", None):
            negative("trace-" + str(v), ("inputs", "include_trace"), v)
        for i, values in enumerate(({}, {"d1_5": 100, "d1_6": "100"}, {"d1_5": "100", "other": "100"})):
            negative("refresh-form-" + str(i), ("inputs", "edits"), values)
        apply = deepcopy(normal)
        apply["action"] = ACTIONS[track] + "-apply"
        for i, values in enumerate((("", "100"), ("100", "deferred"), ("NaN", ""), ("97.99", ""),
                                    ("100", "102.01"))):
            apply["inputs"]["edits"] = paired(EDITORS[track], values)
            add("invalid_option", "bounded-clock-" + str(i), apply, None)
        apply["inputs"]["edits"] = paired(EDITORS[track], ("100", ""))
        add("invalid_option", "unknown-apply-override", apply, None, {"lineEdit": "100"})
    add("reimport", "after", normal, want)


def d_event(field):
    _, event, a, b = field
    if event in ("apply", "refresh"):
        return [event]
    if event in ("read_mhz", "parse_mhz", "request_mhz"):
        return [event, a, float(b)]
    if event == "format_g6":
        return [event, float(a), b]
    if event == "delay_us":
        return [event, int(a)]
    if event == "await_capture":
        return [event, a]
    return [event, a, b]


def validate(case, row, counts):
    track, build, group, name, data, _, want = case
    ident = "/".join((track, build, group, name))

    def eq(actual, expected, what):
        if actual != expected:
            raise ValueError(f"{ident} {what}: expected {expected!r}, received {actual!r} ({row['detail']})")
        counts["assertions"] += 1

    eq(row["accepted"], want is not None, "acceptance")
    if want is None:
        eq(row["fields"], [], "fields after rejection")
        eq(row["edits"], {}, "editors after rejection")
        eq(bool(row["detail"]), True, "diagnostic after rejection")
        counts["rejected"] += 1
        return
    counts["accepted"] += 1
    eq(row["board"], data["board"], "board")
    eq(row["action"], data["action"], "action")
    eq(row["panel"], "w790_vrm_module" if track == "c" else "w790_mb", "panel")
    eq(row["edits"], want["edits"], "editor names and text")
    matching = defaultdict(list)
    for i, entry in enumerate(row["fields"]):
        matching[entry[0]].append((i, entry))

    def one(control):
        eq(len(matching[control]), 1, control + " multiplicity")
        return matching[control][0][1]

    for control, (raw, display) in want.get("fields", {}).items():
        entry = one(control)
        for actual, expected, part in ((entry[2], raw, "raw"), (entry[3], display, "display")):
            if expected is not None:
                eq(float(actual) if isinstance(expected, float) else actual, expected, control + " " + part)
    for control in want.get("absent", ()):
        eq(len(matching[control]), 0, control + " absence")
    if "order" in want:
        positions = [matching[key][0][0] for key in want["order"]]
        eq(positions, sorted(positions), "ordered publications")
    if "requests" in want:
        for name, expected in zip(("clk1_requests", "clk0_requests"), want["requests"], strict=True):
            field = one(name)
            eq([float(s) for s in field[2].split(", ") if s], expected, name + " arguments")
            eq(field[3], str(len(expected)), name + " count")
    if "b_trace" in want:
        field = one("vcore_fivra_trace")
        eq(json.loads(field[2]), want["b_trace"], "complete original trace")
        eq(int(field[3]), len(want["b_trace"]), "trace length")
    if "d_trace" in want:
        events = [d_event(entry) for _, entry in matching["bclk_event"]]
        eq(events, want["d_trace"], "ordered clock events")


def run(args):
    cases, identifiers, sources = [], set(), {}
    public = args.public or args.private_registry
    older_path = REPORT / "six-w790.json"
    older = json.loads(older_path.read_bytes())
    for track in "abcd":
        path = REPORT / f"r7-w790-{track}-rea.json"
        original = json.loads(path.read_bytes())
        metadata = original.get("originals", original.get("sources"))
        entries = {}
        for abi in ("elf", "pe"):
            record = metadata[abi]
            spans = next(record[k] for k in ("functions", "spans", "functions_replayed") if k in record)
            symbol = "dialog" if track == "c" else "apply"
            anchor = spans[symbol]
            name = {"a": "w790_mb::on_pushButton_clicked", "b": "w790_mb::on_pushButton_clicked",
                    "c": "w790_vrm_module constructor", "d": "w790_mb::on_pushButton_7_clicked"}[track]
            entries[abi] = {"image_sha256": record["sha256"], "symbol": name, "coordinate": "ELF VA" if abi == "elf" else "PE RVA",
                            "address": anchor.get("address", anchor.get("rva")), "span_bytes": anchor.get("size", anchor.get("bytes")),
                            "span_sha256": anchor["sha256"]}
        sources[track] = {"report": str(path.relative_to(ROOT).as_posix()), "sha256": sha(path.read_bytes()), "entries": entries}
        for build in BUILDS:
            def add(group, name, data, want, overrides=None):
                ident = (track, build, group, name)
                if ident in identifiers:
                    raise ValueError(f"Duplicate case {ident}")
                identifiers.add(ident)
                cases.append((*ident, deepcopy(data), deepcopy(overrides), deepcopy(want)))
            original_cases(track, build, add, original)
            if track in RAILS:
                voltage_cases(track, build, add)
            elif track == "c":
                startup_cases(build, add)
            else:
                clock_cases(build, add, original)
                # The ELF replay logged formatter inputs and a pinned Qt DLL supplied text.
                index = next(i for i, row in enumerate(older["clock_cases"]) if "+infinity" in row["qt_g6_inputs"])
                fixture = older["clock_cases"][index]
                base = list(bytes.fromhex(fixture["e7_e6_e5_e4"]))
                reads = [base + [whole] for whole in fixture["f0_e0"]]
                shown = older["qt_native_format"]["fd1_fd0_rendered"][index]
                fields = {key: (float(value), text) for key, value, text in zip(EDITORS["d"], fixture["qt_g6_inputs"], shown, strict=True)}
                add("legacy_clock_fixture", str(index), capture("d", "refresh", build, fd1=reads[0], fd0=reads[1]),
                    {"edits": {}, "fields": fields})
            boundary_cases(track, build, add, public)

    def protocol(case):
        # Fixed decimal tokens preserve small nonintegral suffixes beyond binary64 precision.
        raw = re.sub(r'"@number\(([-+.0-9eE]+)\)"', r'\1', packed(case[4]))
        return "\n".join((case[0], raw, packed(case[5]))) + "\n"

    inputs = "".join(protocol(case) for case in cases).encode("ascii")
    command = [str(args.probe.resolve())] + (["--public"] if public else [])
    observed = subprocess.run(command, input=inputs, stdout=subprocess.PIPE, check=True, timeout=120).stdout
    rows = [json.loads(line) for line in observed.splitlines()]
    counts = defaultdict(Counter)
    starting = {}
    witnesses = {}
    for case, row in zip(cases, rows, strict=True):
        track, build, group, name = case[:4]
        bucket = counts[track, group]
        bucket["model_calls"] += 1
        validate(case, row, bucket)
        if group == "reimport":
            if name == "before":
                starting[track, build] = row
            else:
                if row != starting[track, build]:
                    raise ValueError(f"{track}/{build}: whole result changed after rejected cases")
                bucket["assertions"] += 1
        if (track, group, name) in (
                ("a", "fixed_observation", "apply-both-rounded"), ("b", "fixed_observation", "59"),
                ("c", "fixed_observation", "normal-distinct"), ("d", "partial_clock_refresh", "split-1-True")) and build == BUILDS[0]:
            witnesses[track] = {"case": group + "/" + name, "fields": [entry[:1] + entry[2:] for entry in row["fields"]
                                if entry[0] not in ("vcore_fivra_trace", "bclk_event")]}

    total = sum(counts.values(), Counter())
    source_ids = {(x[0], x[3].split("/")[0]) for x in cases if x[2] == "fixed_observation"}
    by_group = {group: dict(sorted(sum((v for (t, g), v in counts.items() if g == group), Counter()).items()))
                for group in sorted({g for _, g in counts})}
    by_track = {track: dict(sorted(sum((v for (t, g), v in counts.items() if t == track), Counter()).items()))
                for track in "abcd"}
    entry = "four directly invoked C++ W790 track decoders"
    if public:
        entry = ("public capture/edit functions with seven private registration entries in the baseline board core"
                 if args.private_registry else "public capture/edit functions in the integrated board core")
    return {"schema": "octool.r7.w790.state.v1", "platform": "W790", "baseline": "ef08469", "entry": entry,
            "source_builds": list(BUILDS), "hardware_accessed": False, "source_reports": sources,
            "legacy_clock_source": {"path": older_path.relative_to(ROOT).as_posix(), "sha256": sha(older_path.read_bytes()),
                                    "scope": "Clock case 4 supplies the ELF refresh formatter inputs and the separately observed Qt DLL strings."},
            "method": "One process receives fixed source observations and finite owned-model variations. Each input is parsed by C++. "
                      "Independent expectations use integer/Fraction arithmetic, IEEE binary32 conversion, named prior values and original Qt events.",
            "counts": {**dict(sorted(total.items())), "distinct_probe_requests": len({protocol(c) for c in cases}),
                       "archived_paired_source_scenarios": len(source_ids),
                       "native_comparisons_to_recorded_observations": by_group["fixed_observation"]["model_calls"],
                       "native_comparisons_to_older_split_clock_evidence": by_group["legacy_clock_fixture"]["model_calls"],
                       "new_original_runs": 0, "static_only_claims": 0, "hardware_transactions": 0},
            "by_track": by_track, "by_group": by_group, "witnesses": witnesses,
            "requests_sha256": sha(inputs), "normalized_results_sha256": sha("\n".join(packed(r) for r in rows).encode("ascii")),
            "limits": ["Readback values and polling counts describe the supplied capture. Hardware voltage, clock frequency, timing and acceptance remain unmeasured.",
                       "Scalar rejects, missing replies, prior-state variation and caller-only limits exercise the owned model. Original witnesses reuse archived paired ELF/PE normal observations.",
                       "Board identity tests in direct mode exercise each decoder's board/action guard. Public PCI/GNR and registry routing require a probe linked to the registered board core."]}


def verify_source_bytes(report, elf, pe):
    source_type = runpy.run_path(str(ROOT / "analysis/tools/check-r4-evidence.py"))["Source"]
    checked = 0
    for abi, path in (("elf", elf), ("pe", pe)):
        entries = [v["entries"][abi] for v in report["source_reports"].values()]
        expected_hashes = {x["image_sha256"] for x in entries}
        if len(expected_hashes) != 1:
            raise ValueError("Track image hash disagreement for " + abi)
        image = source_type(abi, path.read_bytes(), expected_hashes.pop())
        spans = {(int(x["address"], 16), x["span_bytes"], x["span_sha256"]) for x in entries}
        for address, length, expected in sorted(spans):
            if sha(image.read(address, length)) != expected:
                raise ValueError(f"Source span mismatch in {abi} at {address:#x}")
            checked += 1
    return checked


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True, help="Compiled r7-w790-state-probe.cpp for the core under test")
    parser.add_argument("--elf", type=Path, help="Optionally verify exact archived function ranges against this original ELF")
    parser.add_argument("--pe", type=Path, help="Original Windows PE for the paired static byte check")
    routing = parser.add_mutually_exclusive_group()
    routing.add_argument("--public", action="store_true", help="Use public capture/edit functions in the integrated board core")
    routing.add_argument("--private-registry", action="store_true", help="Use public functions linked with a private registration table")
    files = parser.add_mutually_exclusive_group()
    files.add_argument("--output", type=Path)
    files.add_argument("--check", type=Path)
    args = parser.parse_args()
    if bool(args.elf) != bool(args.pe):
        parser.error("--elf and --pe must be supplied together")
    report = run(args)
    if args.elf:
        print(f"Verified two source image hashes and {verify_source_bytes(report, args.elf, args.pe)} distinct function spans.")
    data = (json.dumps(report, ensure_ascii=True, indent=2) + "\n").encode("ascii")
    if args.output:
        args.output.write_bytes(data)
    if args.check and args.check.read_bytes() != data:
        raise ValueError(f"Report differs from {args.check}")
    print(packed(report["counts"]))


if __name__ == "__main__":
    main()

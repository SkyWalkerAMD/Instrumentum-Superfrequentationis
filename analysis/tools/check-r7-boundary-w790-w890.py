#!/usr/bin/env python3
"""Compare the registered W790/W890 public capture APIs with healthy OCTool 1.5.06 UI replays.

The checker links the supplied product archive every time. An optional second
probe using the same two-line protocol must produce the same public results.
"""
import argparse
from collections import Counter
from copy import deepcopy
from dataclasses import dataclass, field
from hashlib import sha256
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
WORK = ROOT / ".tmp-codex/r7-85_x_w790w890"
ARCHIVE = ROOT / ".tmp-codex/r7-89_int_gui/core/liboctool_core.a"
PROBE = "analysis/tools/r7-trx50-state-probe.cpp"
FIXTURES = ROOT / "analysis/fixtures"
ORACLES = ("replay-r7-global-route.py", "replay-r7-w790-a.py", "replay-r7-w790-b.py",
           "replay-r7-w790-c.py", "check-r7-w890-edition.py")
ROUTE, W790A, W790B, W790C, EDITION = (runpy.run_path(str(TOOLS / name)) for name in ORACLES)
W890A, W890D = EDITION["A"], EDITION["D"]
RAILS = W790A["RAILS"]
EDITORS = W890D["EDITS"]
LABELS = W890D["LABELS"]
BOARDS = ("w790", "w890")
SLOTS = {"w790": "r7-w790-mb-voltage-apply", "w890": "r7-w890-d-board-voltage-apply"}
VRMS = {"w790": "r7-w790-c-vrm-startup", "w890": "r7-w890-a-rail-window"}
BUILDS = {"elf": "linux-1506", "pe": "windows-1506"}
HEALTHY_FIXTURE_SHA256 = {
    "r7-w790-mb-voltage-apply": "556b5e50c294ebb63a84e7c21fa7bc45ae23a730e6aa744a20681cea8ccfd2b6",
    "r7-w790-c-vrm-startup": "856a9c3468b185f211b14155acd318f2f7961937fd979f91d423e4f3afd1788b",
    "r7-w890-d-board-voltage-apply": "44959f83b6ade5b5a87ee0f453ec1a8492495c86f842409a342428a3912b3019",
    "r7-w890-a-rail-window": "fc5392c5579c94e37be9e0624b18f9e0a94728f1ee3f5a6a6696685128b18878",
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def equal(got, want, label):
    if got != want:
        raise ValueError(f"{label}: received {got!r}, expected {want!r}")


def encoded(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=True, separators=(",", ":"), allow_nan=False)


def digest(value):
    return sha256(value).hexdigest()


def signature(value):
    return digest(encoded(value).encode())


def file_hash(path):
    with path.open("rb") as stream:
        h = sha256()
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def fixture(name):
    raw = (FIXTURES / (name + ".json")).read_bytes()
    equal(digest(raw), HEALTHY_FIXTURE_SHA256[name], "pinned healthy source fixture " + name)
    return json.loads(raw)


def with_build(capture, abi):
    cap = deepcopy(capture)
    inputs = cap["inputs"]
    if "original_os" in inputs:
        inputs["original_os"] = BUILDS[abi].split("-")[0]
    else:
        inputs["source_build"] = BUILDS[abi]
    return cap


def names(board):
    count = 4 if board == "w790" else 6
    return EDITORS[:count], LABELS[:count]


class FourRailButton(W790A["Board"]):
    """Observe both controller receivers in one native Qt invocation; return at each setter entry."""

    def connect(self):
        super().connect()
        config = W790B["WIN"] if self.win else W790B["ELF"]
        self.hook(self.slide + config["wr0"][0], "set-vcore")
        if not self.win:
            self.hook(config["wr1"][0], "set-fivra")

    def external(self, op):
        first, second = (self.get(r) for r in self.args[:2])
        if op == "text":
            dest, receiver = (second, first) if self.win else (first, second)
            member = receiver - W790A["WIDGETS"]
            if member in W790B["EDITS"]:
                edit = EDITORS[W790B["EDITS"].index(member)]
                self.cpu.mem_write(dest, W790A["u64"](self.intern(self.form.get(edit, ""))))
                self.set("rax", dest)
                return
        if op in ("set-vcore", "set-fivra", "set-faon", "set-ehv"):
            rail = op[4:]
            # In the PE the page-one setter entry is shared by two different receivers.
            if self.win and rail == "ehv" and first == W790A["CONTROLLERS"][0xbe]:
                rail = "fivra"
            i = RAILS.index(rail)
            device = W790A["ROUTES"][i][0]
            equal(first, W790A["CONTROLLERS"][device], "W790 setter receiver")
            mv = second & 0xffffffff
            low, high = (950, 1100) if rail == "faon" else (1700, 1900)
            require(low <= mv <= high, "W790 replay accepts only the fixed ordinary edit corpus")
            self.events.append(["request", EDITORS[i], hex(device), mv])
            return
        super().external(op)


@dataclass
class Expect:
    panel: str
    editors: tuple = ()
    edit_text: dict = field(default_factory=dict)
    edit_caption: dict = field(default_factory=dict)
    display: dict = field(default_factory=dict)
    raw: dict = field(default_factory=dict)
    caption: dict = field(default_factory=dict)
    domain: tuple = ()
    sequence: list = field(default_factory=list)


@dataclass
class Case:
    group: str
    name: str
    capture: object
    expected: object
    edits: object = None
    repeat: str = ""

    def wire(self):
        raw = self.capture if isinstance(self.capture, str) else encoded(self.capture)
        return raw + "\n" + encoded(self.edits) + "\n"


class Suite:
    def __init__(self):
        self.cases = []
        self.originals = []
        self.witness = {}

    def observed(self, abi, kind, name, value):
        self.originals.append([abi, kind, name, signature(value)])

    def add(self, group, name, capture, expected, edits=None, repeat=""):
        self.cases.append(Case(group, name, capture, expected, edits, repeat))

    def compare(self, probe, additional):
        stream = "".join(c.wire() for c in self.cases)
        def invoke(executable):
            out = subprocess.run([str(executable.resolve())], input=stream, capture_output=True,
                                 encoding="utf-8", check=True, timeout=150)
            return [json.loads(line) for line in out.stdout.splitlines()]
        results = invoke(probe)
        equal(len(results), len(self.cases), "public response count")
        if additional:
            other = invoke(additional)
            equal(len(other), len(results), "independent response count")
            for case, first, second in zip(self.cases, results, other, strict=True):
                require(first == second, "independent public probe differs for " + case.name)
        checks, groups, ledger, results_seen = Counter(), {}, {}, {}
        for case, response in zip(self.cases, results, strict=True):
            require(case.name not in results_seen, "duplicate case name " + case.name)
            def match(what, got, want):
                equal(got, want, case.name + "/" + what)
                checks[case.group] += 1
            want = case.expected
            result_sha = signature(response)
            if want is None:
                match("error", response["error"], -22)
                match("message", bool(response["detail"]), True)
                match("discarded fields", response["fields"], [])
                match("discarded editors", response["editors"], [])
            else:
                match("error", response["error"], 0)
                match("board", response["board"], case.capture["board"])
                match("action", response["action"], case.capture["action"])
                match("panel", response["panel"], want.panel)
                ids = [f[0] for f in response["fields"]]
                # BCLK emits one row named bclk_event for each trace event.
                trace_key = ("bclk_event" if case.capture["action"].startswith("mb-bclk-")
                             and case.capture["inputs"].get("include_trace") else None)
                controls = [key for key in ids if key != trace_key]
                match("unique named controls", len(set(controls)), len(controls))
                match("nonempty fields", bool(ids), True)
                fields = {f[0]: f[1:] for f in response["fields"]}
                editors = {e[0]: e[1:] for e in response["editors"]}
                match("ordered editors", [e[0] for e in response["editors"]], list(want.editors))
                for key in want.editors:
                    match(key + " text range", editors[key][2:], [-1, -1])
                for key, value in want.edit_text.items():
                    match(key + " editor text", editors[key][1], value)
                for key, value in want.edit_caption.items():
                    match(key + " editor caption", editors[key][0], value)
                for column, values in enumerate((want.caption, want.raw, want.display)):
                    for key, value in values.items():
                        match(key + (" caption", " raw", " display")[column], fields[key][column], str(value))
                if want.domain:
                    match("public event order", [key for key in ids if key in want.domain], want.sequence)
                if case.repeat:
                    match("complete output after intervening captures", result_sha, results_seen[case.repeat])
            results_seen[case.name] = result_sha
            groups.setdefault(case.group, Counter())["rejected" if want is None else "accepted"] += 1
            ledger.setdefault(case.group, []).append([case.name, digest(case.wire().encode()), result_sha])
        summary = {name: dict(totals, assertions=checks[name], ordered_case_sha256=signature(ledger[name]))
                   for name, totals in sorted(groups.items())}
        return summary, dict(public_capture_calls=len(results), distinct_capture_and_edit_inputs=len(
            {case.wire() for case in self.cases}), accepted=sum(c.expected is not None for c in self.cases),
            rejected=sum(c.expected is None for c in self.cases), public_assertions=sum(checks.values()),
            public_edit_calls=sum(c.edits is not None for c in self.cases), public_result_stream_sha256=signature(results))


def healthy_routes(suite, images):
    menu = ROUTE["MENU"]
    original = menu["load_fixture"]()
    for fn in original["functions"]:
        equal(images["elf"].read(fn["address"], fn["size"]), bytes.fromhex(fn["code_hex"]), fn["symbol"])
    for literal in original["literals"]:
        equal(images["elf"].string(literal["address"]), literal["text"], "menu literal")
    ctors = {rva: ROUTE["INTEL_CTORS"][rva] for rva in (0xd5acb0, 0xd5f260, 0xd65920, 0xd6a820, 0x7a6330)}
    identities = ROUTE["pe_panel_names"](images["pe"], ctors)
    routes = {}
    for profile in ROUTE["fixture_data"]():
        board = profile["id"]
        if board not in BOARDS:
            continue
        win = ROUTE["pe_intel"](images["pe"], identities, "actionW790_MB", profile)
        equal(win["outcome"], "returned", board + " PE menu return")
        elf = ROUTE["elf_intel"](original, "actionW790_MB", profile)
        base = [board + "_mb", board + "_vrm_module"]
        equal(elf, base, board + " ELF window order")
        equal(win["windows"], base + (["gnr_tuners"] if board == "w890" else []), board + " PE window order")
        routes[board] = {"elf": elf, "pe": win["windows"]}
        for abi, windows in routes[board].items():
            suite.observed(abi, "workstation_menu", board, windows)
    suite.witness["normal_workstation_menu_windows"] = routes
    return routes, next(f for f in original["functions"] if f["symbol"] == menu["W790"])


def endpoint(board, cap, edits):
    inputs = cap["inputs"]
    controls, labels = names(board)
    form = {key: inputs["edits"].get(key, "") for key in controls}
    form.update(edits or {})
    return inputs, controls, labels, form


def voltage_observation(board, machine, cap, overrides):
    inputs, controls, labels, form = endpoint(board, cap, overrides)
    want = Expect(board + "_mb", controls, edit_text=form)
    if board == "w790":
        raw = [bytes(inputs["readbacks"][r]).hex() for r in RAILS]
        events = machine.run({"action": "apply", "edits": form, "readbacks": raw})["events"]
        reads = [e[1] + "_reply" for e in events if e[0] == "read"]
        for e in events:
            if e[0] == "read":
                want.raw[e[1] + "_reply"] = e[2]
        want.raw["capture_state"] = "w790_mb::refresh"
        want.display["capture_state"] = "returned"
        publications = [e[1:] for e in events if e[0] == "label"]
    else:
        prior = [inputs["prior_labels"][k] for k in labels]
        mv = [inputs["readback_mv"][k] for k in labels]
        case = W890D["sample"]("healthy", first=list(form.values()), readback=mv, prior=prior)
        observed = machine.run(case)
        equal(observed["boundary"], "returned", "W890 healthy completion")
        events = observed["events"]
        counts = Counter(e[0] for e in events)
        want.raw.update(ec_reads=counts["byte-read"], typed_getter_entries=counts["getter"],
                        typed_getter_returns=counts["getter"], qt_setters=observed["setters"], outcome="returned")
        publications = [e[1:] for e in events if e[0] == "publish"]
        reads = [k + "_readback" for k in labels]
        for (key, val), offset, edit in zip(publications, machine.s["labels"], controls, strict=True):
            caption = machine.captions[offset][0]
            want.raw[key] = want.display[key + "_readback"] = val
            want.caption[key] = want.edit_caption[edit] = caption
        for e in events:
            if e[0] == "request":
                _, edit, parent, method, _ = e
                want.caption[edit] = f"{want.edit_caption[edit]} request (mV) / {method} / parent {parent}"
    requests = [e for e in events if e[0] == "request"]
    equal([e[1] for e in requests], [c for c in controls if form[c]], board + " original active field order")
    equal([p[0] for p in publications], list(labels), board + " original publication order")
    notices = [e for e in events if e[0] == "notice"]
    equal(len(notices), 1, board + " single original modal")
    equal(sum(e[0] == "refresh" for e in events), 1, board + " single original nested refresh")
    want.caption["pushButton"], want.display["pushButton"] = notices[0][1:]
    for e in requests:
        want.display[e[1]] = e[-1]
    want.display.update(publications)
    if board == "w790":
        equal(reads, [r + "_reply" for r in RAILS], "W790 original getter order")
        order = {"request": lambda e: e[1], "notice": lambda e: "pushButton", "refresh": lambda e: "refresh",
                 "read": lambda e: e[1] + "_reply", "label": lambda e: e[1]}
        want.sequence = [order[e[0]](e) for e in events if e[0] in order]
    else:
        # Voltage readback fields describe the first six typed getter returns. There are 14 in total.
        published = [e[1] for e in events if e[0] == "publish"]
        getter_positions = [i for i, e in enumerate(events) if e[0] == "getter"]
        require(getter_positions[-1] < next(i for i, e in enumerate(events) if e[0] == "publish"),
                "W890 getters precede voltage publication")
        want.sequence = [e[1] for e in requests] + ["pushButton", *reads, *published]
    want.domain = (*controls, *labels, *reads, "refresh", "pushButton")
    return want, events


def voltage_cases(board, abi):
    base = with_build(fixture(SLOTS[board]), abi)
    controls, labels = names(board)
    yield "fixture", base, None
    common = dict(zip(controls, W890D["NORMAL"][:len(controls)], strict=True))
    yield "aligned-edit-text", base, common
    yield "all-blank", base, dict.fromkeys(controls, "")
    for control in controls:
        form = dict.fromkeys(controls, "")
        form[control] = common[control]
        yield "only-" + control, base, form
    for i, label in enumerate(labels):
        c = deepcopy(base)
        if board == "w790":
            c["inputs"]["readbacks"][RAILS[i]][2] += i + 2
        else:
            c["inputs"]["readback_mv"][label] += i + 2
        yield "change-" + label, c, None


def primary_buttons(suite, abi, boards, routes):
    measured = {}
    # Alternate the two families even when identically named controls are active.
    rows = {k: list(voltage_cases(k, abi)) for k in BOARDS}
    witnesses = {}
    for index in range(max(map(len, rows.values()))):
        for board in BOARDS:
            if index >= len(rows[board]):
                continue
            tag, cap, overrides = rows[board][index]
            expected, events = voltage_observation(board, boards[board], cap, overrides)
            equal(expected.panel, routes[board][abi][0], "original board menu to healthy Apply")
            labels = names(board)[1]
            displayed = {key: expected.display[key] for key in labels}
            if tag == "fixture":
                measured[board] = displayed
            else:
                differences = [key for key in labels if displayed[key] != measured[board][key]]
                equal(differences, [tag[7:]] if tag.startswith("change-") else [], board + "/" + tag)
            if tag == "aligned-edit-text":
                witnesses[board] = dict(editor_order=list(expected.editors), requested=[
                    e[1:] for e in events if e[0] == "request"], readback_mV=displayed,
                    notices=[e[1:] for e in events if e[0] == "notice"], public_order=expected.sequence,
                    editor_captions=expected.edit_caption if expected.edit_caption else None)
            suite.observed(abi, board + "_primary_apply", tag, events)
            suite.add("original primary buttons", f"{abi}/{board}/primary/{tag}", cap, expected, overrides)
    suite.witness.setdefault("same_first_four_editor_texts", {})[abi] = witnesses
    common = list(witnesses["w790"]["requested"])
    equal([(r[0], r[-1]) for r in common], [(r[0], r[-1]) for r in witnesses["w890"]["requested"][:4]],
          "same first four typed arguments across boards")
    require(all(measured["w790"][k] != measured["w890"][k] for k in LABELS[:4]),
            "the fixed captures have distinguishable old readings for the shared label names")
    return measured


def independent_vrm(suite, abi, paths, image, reader, decimal, qt_path, routes):
    cap = with_build(fixture(VRMS["w790"]), abi)
    inputs = cap["inputs"]
    devices = [inputs["devices"][key] for key in ("vrm152c", "vrm1528")]
    words = [[inputs["first_refresh_words"][r][k] for k in ("vmin", "vmax")] for r in RAILS]
    case = W790C["fixture"]("healthy", modes=[d["vout_mode_by_page"] for d in devices],
                            initial=[d["initial_page"] for d in devices],
                            accepted=[d["select_zero_accepted"] for d in devices],
                            ready_after=[d["busy_before_ready"] for d in devices], words=words)
    state = W790C["DialogConstruction"](image, abi).run_case(case)
    equal((state["outcome"], state["first_refresh_reached"]), ("returned", True), "W790 VRM original return")
    edits = state["voltage_edits"]
    want = Expect(routes["w790"][abi][1], display=dict(edits, capture_state="returned"),
                  domain=tuple(edits), sequence=list(edits))
    for dev, page, cmd, word, _mv in state["physical_device_page_command_word_mV"]:
        i = 2 * W790C["DEVICES"].index(dev) + page
        key = RAILS[i] + ("_vmin_readback" if cmd == W790C["COMMANDS"][0] else "_vmax_readback")
        want.raw[key] = word
    suite.observed(abi, "w790_vrm_construction_and_first_refresh", "fixture", state)
    suite.add("original VRM windows", abi + "/w790/vrm", cap, want)
    cap = with_build(fixture(VRMS["w890"]), abi)
    inputs = cap["inputs"]
    trace, mode = inputs["refresh_trace"], inputs["mode_reply_at_80"]
    w, r6 = W890A["W"], W890A["R6"]
    if abi == "elf":
        lookup = reader.read
        code, _spans = W890A["rail_return_fixture"](lookup)
        ctl_code = w.instruction_fixture(lookup, r6["BIND"])
        controllers = r6["controller_images"](ctl_code, lookup, mode)
        m = W890A["ELFRail"](code, lookup, None, w.qt_module.QtGeneralNumber(paths["elf"]), controllers,
                              "vcore", (), (), trace, {}, ())
        m.setter_sites = []
        equal(m.run("rail-refresh", instruction_limit=50000)["outcome"], "returned", "W890 ELF VRM return")
        published = [(r6["OFFSETS"][rail][i], v) for rail, i, v in m.published]
        seen, readers = m.count, m.reader_calls
        form = W890A["rail_bindings"](lookup, 0xa41950, 24423, "rbp", "r15")
    else:
        code = W890A["reader_chunks"](image, {**W890A["RAILS_WIN"], **W890A["GATE_WIN"]})
        controllers = r6["pe_controller_images"](image, mode)
        transcript = W890A["Transcript"](trace)
        m = EDITION["WindowsPanel"](code, W890A["windows_ports"](W890A["RAIL"]), controllers, transcript, W890A["RAIL"])
        m.decimal, m.general, m.format_calls = decimal, EDITION["WindowsGeneral"](qt_path), 0
        m.run()
        published, seen, readers = transcript.published, transcript.seen, transcript.readers_entered
        form = W890A["rail_bindings"](reader.read, 0xd6efd0, 0x5724, "rsi", "rbx")
    values = [(form[offset][0], val) for offset, val in published]
    equal((seen, len(values), len(readers)), (len(trace), 42, 4), "W890 four-controller VRM completion")
    want = Expect(routes["w890"][abi][1], raw={"rail_published": len(values), "rail_refresh_transfers": seen})
    for key, value in values:
        (want.raw if key.startswith("comboBox") else want.display)[key] = value
    want.domain = tuple(k for k, _ in values)
    want.sequence = list(want.domain)
    suite.observed(abi, "w890_vrm_refresh", "fixture", [values, seen, readers])
    suite.add("original VRM windows", abi + "/w890/vrm", cap, want)
    suite.witness.setdefault("independent_VRM_windows", {})[abi] = {
        "w790": {"panel": routes["w790"][abi][1], "published_voltage_fields": edits},
        "w890": {"panel": want.panel, "published_controls": len(values), "first_seven": values[:7],
                 "ordered_controls_and_values_sha256": signature(values)}}


def retained_labels(suite, abi, measured):
    old790, old890 = (measured[b] for b in BOARDS)
    w790, w890 = (with_build(fixture(SLOTS[b]), abi) for b in BOARDS)
    w790["inputs"]["prior_labels"] = old790
    w890["inputs"]["prior_labels"] = old890
    for data in w790["inputs"]["readbacks"].values():
        data[2] += 3
    fresh = {k: int(v) + 23 for k, v in old890.items()}
    w890["inputs"]["readback_mv"] = fresh
    for i in range(7):
        if i < 4:
            c = deepcopy(w790)
            c["inputs"]["readbacks"][RAILS[i]] = None
            prefix = [r + "_reply" for r in RAILS[:i]]
            want = Expect("w790_mb", EDITORS[:4], display=dict(old790, capture_state="awaiting_capture"),
                          raw={k: "Previous display" for k in old790}, domain=tuple(r + "_reply" for r in RAILS),
                          sequence=prefix)
            want.raw["capture_state"] = RAILS[i]
            for rail, key in zip(RAILS[:i], prefix, strict=True):
                want.raw[key] = bytes(c["inputs"]["readbacks"][rail]).hex()
            suite.add("model retained readbacks", f"{abi}/w790/missing-{RAILS[i]}", c, want)
        c = deepcopy(w890)
        c["inputs"]["after_qt_setters"] = i
        display = {k: fresh[k] if n < i else old890[k] for n, k in enumerate(LABELS)}
        raw = {k: fresh[k] if n < i else "" for n, k in enumerate(LABELS)}
        raw.update({k + "_readback": v for k, v in fresh.items()})
        raw.update(qt_setters=i, typed_getter_returns=14, outcome=f"setter-{i}")
        suite.add("model retained readbacks", f"{abi}/w890/after-{i}", c,
                  Expect("w890_mb", EDITORS, raw=raw, display=display, domain=LABELS, sequence=list(LABELS)))
    suite.witness.setdefault("retained_readbacks", {})[abi] = {
        "w790_previous_mV": old790, "w790_missing_read": "All four prior labels survive each of the four missing-reply positions.",
        "w890_previous_mV": old890, "w890_getters_mV": fresh,
        "w890_after_two": {k: str(fresh[k]) if i < 2 else old890[k] for i, k in enumerate(LABELS)}}


# Shipped capture/action contracts. The four principal healthy fixtures also
# receive full comparisons with independently executed stock menu and window code.
ACTIONS = {
    "faon-ehv-voltage-apply": ("_mb", EDITORS[2:4], "capture_state", "returned"),
    "faon-ehv-voltage-refresh": ("_mb", (), "capture_state", "returned"),
    "vcore-fivra-voltage-apply": ("_mb", EDITORS[:2], "capture_state", "returned"),
    "vcore-fivra-voltage-refresh": ("_mb", (), "capture_state", "returned"),
    "vrm-voltage-startup": ("_vrm_module", (), "capture_state", "returned"),
    "mb-bclk-apply": ("_mb", ("d1_5", "d1_6"), "capture_state", "returned"),
    "mb-bclk-refresh": ("_mb", (), "capture_state", "returned"),
    "mb-voltage-apply": ("_mb", EDITORS[:4], "capture_state", "returned"),
    "board-vcore1-refresh": ("_mb", (), "refresh_outcome", "returned"),
    "vrm-rail-refresh": ("_vrm_module", (), "rail_outcome", "refreshed"),
    "board-ec-rails-refresh": ("_mb", (), "outcome", "returned"),
    "board-loadline-apply": ("_mb", ("lineEdit_12", "lineEdit_13", "lineEdit_20", "lineEdit_21"), "outcome", "returned"),
    "board-loadline-refresh": ("_mb", (), "outcome", "before-next-setter"),
    "board-voltage-apply": ("_mb", EDITORS, "outcome", "returned"),
}
FIXTURE_ENDPOINTS = {
    "r7-w790-b-voltage-caller-limit": "caller_handoff", "r7-w790-b-voltage-missing-reply": "awaiting_capture",
    "r7-w790-c-vrm-pending": "waiting-mode", "r7-w790-d-bclk-pending": "awaiting_capture",
    "r7-w790-mb-voltage-pending": "awaiting_capture", "r7-w890-a-board-prefix": "before-read-block",
    "r7-w890-b-ec-rails-partial": "before-qt-setter", "r7-w890-d-board-voltage-partial": "setter-2",
}


def public_routes(suite):
    paths = [p for board in BOARDS for p in sorted(FIXTURES.glob(f"r7-{board}-*.json"))]
    etypes, public = set(), {}
    for p in paths:
        cap = json.loads(p.read_bytes())
        board, action = cap["board"], cap["action"]
        etypes.add(action)
        owner, editors, code, status = ACTIONS[action]
        # W790 capture_state stores the display-state in its display column and its endpoint in raw.
        fields = {"display" if code == "capture_state" else "raw": {code: FIXTURE_ENDPOINTS.get(p.stem, status)}}
        expected = Expect(board + owner, editors, **fields)
        public[p.stem] = (cap, expected)
        suite.add("registered fixture contracts", p.stem, cap, expected)
        other = "w890" if board == "w790" else "w790"
        suite.add("other board action", p.stem + "/other-board", dict(cap, board=other, gnr_sp=(other == "w890")), None)
    equal(etypes, set(ACTIONS), "fixture coverage of the 14 board/action names")
    principal = (SLOTS["w790"], SLOTS["w890"], VRMS["w790"], VRMS["w890"])
    for name in principal:
        cap, expected = public[name]
        for source in principal:
            inputs = public[source][0]["inputs"]
            match = name == source
            suite.add("action and input matrix", f"{name}/inputs-from/{source}", dict(cap, inputs=inputs),
                      expected if match else None, repeat=name if match else "")
        board = cap["board"]
        for vendor in (0x8086, 0x1002, 0x1022, 0xffff):
            for gnr in (False, True):
                # The workstation menu uses a non-AMD predicate. The two selected W890
                # capture formats additionally require an explicitly Intel observation.
                accepted = (gnr == (board == "w890") and
                            (vendor == 0x8086 or (board == "w790" and vendor == 0xffff)))
                suite.add("public vendor and GNR selectors", f"{name}/vendor-{vendor:04x}/gnr-{int(gnr)}",
                          dict(cap, pci_vendor=vendor, gnr_sp=gnr), expected if accepted else None)
        no_gnr = deepcopy(cap)
        del no_gnr["gnr_sp"]
        suite.add("public vendor and GNR selectors", name + "/missing-gnr", no_gnr, None)
        suite.add("public vendor and GNR selectors", name + "/text-gnr", dict(cap, gnr_sp="true"), None)
        suite.add("model input and edit rejection", name + "/truncated-json", encoded(cap)[:-1], None)
        if name in VRMS.values():
            suite.add("model input and edit rejection", name + "/edit-a-read-only-window", cap, None, {"lineEdit": "1785"})
    w790 = public[SLOTS["w790"]][0]
    for rail in RAILS:
        for length in range(4):
            short = deepcopy(w790)
            short["inputs"]["readbacks"][rail] = short["inputs"]["readbacks"][rail][:length]
            suite.add("model input and edit rejection", f"w790/{rail}/short-{length}", short, None)
    for key in ("lineEdit_5", "lineEdit_9"):
        suite.add("model input and edit rejection", "w790/mc-editor-" + key, w790, None, {key: "1100"})
    w890 = public[SLOTS["w890"]][0]
    for key in LABELS:
        missing = deepcopy(w890)
        del missing["inputs"]["readback_mv"][key]
        suite.add("model input and edit rejection", "w890/missing-return/" + key, missing, None)
    for key in EDITORS:
        missing = deepcopy(w890)
        del missing["inputs"]["edits"][key]
        suite.add("model input and edit rejection", "w890/missing-editor/" + key, missing, None)
    suite.add("model input and edit rejection", "w890/unrelated-EC-editor", w890, None, {"lineEdit_6": "1120"})
    for name in reversed(principal):
        cap, expected = public[name]
        suite.add("reopen after rejected inputs", name + "/reopen", cap, expected, repeat=name)
    return {p.name: file_hash(p) for p in paths}


def file_windows(abi, image, menu_fn):
    menu = (menu_fn["address"], menu_fn["size"]) if abi == "elf" else (0xbe5960, 0xbe5b74 - 0xbe5960)
    w890 = W890D["ELF" if abi == "elf" else "PE"]
    spans = dict(workstation_menu=menu, w790_primary_qt_router=W790A["FUNCTIONS"][abi]["qt_metacall"],
                 w790_primary_slot=W790A["FUNCTIONS"][abi]["apply"], w790_board_refresh=W790A["FUNCTIONS"][abi]["refresh"],
                 w790_vrm_constructor=W790C["SPANS"][abi]["dialog"], w790_vrm_refresh=W790C["SPANS"][abi]["refresh"],
                 w890_board_refresh=W890D["B"]["ELF" if abi == "elf" else "PE"]["panel"],
                 w890_vrm_refresh=(0xa479d0, 4635) if abi == "elf" else (0xd6d570, W890A["RAILS_WIN"][0xd6d570]))
    for key in ("router", "apply", "notice_tail", "translate"):
        lo, hi = w890[key]
        spans["w890_primary_" + key] = (lo, hi - lo)
    return {k: {"address": hex(at), "bytes": length, "sha256": digest(image.read(at, length))}
            for k, (at, length) in spans.items()}


def compare_editions(suite):
    by_case = {}
    for abi, kind, name, observed in suite.originals:
        if kind not in ("workstation_menu", "w890_form_translation"):
            by_case.setdefault((kind, name), {})[abi] = observed
    paired = Counter()
    for (kind, name), editions in by_case.items():
        equal(editions["elf"], editions["pe"], "paired healthy native observation " + kind + "/" + name)
        paired[kind] += 1
    caps = suite.witness["same_first_four_editor_texts"]
    elf, pe = (caps[abi]["w890"]["editor_captions"] for abi in BUILDS)
    equal([(key, elf[key], pe[key]) for key in EDITORS if elf[key] != pe[key]],
          [("lineEdit_3", "FAON_1.0v_In", "FAON_0.77v_In")], "W890 edition-specific form translation")
    return dict(sorted(paired.items()))


def build_probe(args, scratch):
    exe = scratch / ("board-probe.exe" if os.name == "nt" else "board-probe")
    flags = ["-std=c++11", "-Wall", "-Wextra", "-Werror", "-Wconversion", "-Wsign-conversion", "-Igui/core", "-Icli"]
    command = [args.cxx, *flags, PROBE, "cli/json.cpp", str(args.archive.resolve()), "-pthread"]
    if os.name == "nt":
        command.append("-Wl,--no-insert-timestamp")
    command += ["-o", str(exe)]
    run = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, check=True, timeout=150)
    require(not run.stderr.strip(), "strict public probe compiler output: " + run.stderr)
    version = subprocess.run([args.cxx, "--version"], capture_output=True, text=True, check=True).stdout.splitlines()[0]
    reproducible_command = ["clang++", *flags, PROBE, "cli/json.cpp", "<registered_core_archive>", "-pthread"]
    if os.name == "nt":
        reproducible_command.append("-Wl,--no-insert-timestamp")
    reproducible_command += ["-o", "<public_probe>"]
    return exe, dict(compiler=version, link_command=command, portable_link_command=reproducible_command, executable_sha256=file_hash(exe),
                     compiler_stdout=run.stdout, compiler_stderr=run.stderr)


def json_bytes(data):
    return (json.dumps(data, ensure_ascii=True, indent=2, allow_nan=False) + "\n").encode("utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive", type=Path, default=ARCHIVE, help="registered static octool_core library")
    parser.add_argument("--cxx", default=os.environ.get("CXX", "clang++"))
    parser.add_argument("--probe", type=Path, help="optional second public probe to compare with the freshly linked probe")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--elf", type=Path, help="already unpacked pinned octool-linux/octool")
    parser.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    parser.add_argument("--qt-core", type=Path, help="pinned Qt5Core.dll, next to Tool.exe by default")
    parser.add_argument("--scratch", type=Path, default=WORK / "tmp")
    parser.add_argument("--runtime-receipt", type=Path, help="optional host build hash, command and verification result")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    require(__debug__, "the original observers require Python assertions")
    args.scratch = args.scratch.resolve()
    args.scratch.mkdir(parents=True, exist_ok=True)
    for key in ("TEMP", "TMP", "TMPDIR"):
        os.environ[key] = str(args.scratch)
    qt_path = args.qt_core or args.windows.with_name("Qt5Core.dll")
    archive_hash = file_hash(args.archive)
    public_sources = [PROBE, "cli/json.cpp", "cli/json.h", "gui/core/board_panel.h", "gui/core/board_panel.cpp"]
    suite, windows = Suite(), {}
    with tempfile.TemporaryDirectory(dir=args.scratch, prefix="boundary-") as build:
        exe, receipt = build_probe(args, Path(build))
        with W890D["B"]["reference_elf"](args) as linux:
            paths = {"elf": linux, "pe": args.windows}
            originals = {abi: W790A["Image"](path, W790A["SOURCE_IDS"][abi]) for abi, path in paths.items()}
            images = {abi: ROUTE["Image"](abi, source.data) for abi, source in originals.items()}
            routes, menu = healthy_routes(suite, images)
            for abi, image in images.items():
                is_pe = abi == "pe"
                qt = W790A["WindowsQtUnsigned"](qt_path) if is_pe else W790A["OriginalQt"](linux)
                nums = (W890D["B"]["PeDecimalNumber"](qt_path) if is_pe else W890D["B"]["ElfDecimalNumber"](linux))
                w790 = FourRailButton(originals[abi], abi, qt)
                w890 = W890D["Panel"](image.reader, W890D["PE" if is_pe else "ELF"], qt, nums)
                w890.translate()
                suite.observed(abi, "w890_form_translation", "six-voltage-captions",
                               [w890.captions[off][0] for off in w890.s["labels"]])
                measured = primary_buttons(suite, abi, dict(w790=w790, w890=w890), routes)
                independent_vrm(suite, abi, paths, originals[abi], image.reader, nums, qt_path, routes)
                retained_labels(suite, abi, measured)
                windows[abi] = file_windows(abi, image, menu)
        paired = compare_editions(suite)
        fixtures = public_routes(suite)
        groups, counts = suite.compare(exe, args.probe)
        equal(file_hash(args.archive), archive_hash, "linked product archive stayed fixed")
        receipt.update(archive_sha256=archive_hash, second_probe_sha256=file_hash(args.probe) if args.probe else None,
                       independent_public_processes=1 + int(bool(args.probe)))
    native_counts = Counter(row[1] for row in suite.originals)
    counts.update(original_menu_calls=native_counts["workstation_menu"],
                  original_primary_apply_calls=sum(native_counts[b + "_primary_apply"] for b in BOARDS),
                  original_VRM_trials=native_counts["w790_vrm_construction_and_first_refresh"] + native_counts["w890_vrm_refresh"],
                  original_form_translations=native_counts["w890_form_translation"],
                  original_observation_records=len(suite.originals), registered_fixture_files=len(fixtures),
                  file_backed_windows=sum(map(len, windows.values())))
    report = dict(schema="octool.r7.boundary.w790-w890.v1", baseline="ef0846966ca380b03d87546c1da618b506dde429",
                  status="passed", hardware_accessed=False, counts=counts,
                  original_observations_by_kind=dict(sorted(native_counts.items())),
                  matching_healthy_ELF_PE_observation_pairs=paired,
                  ordered_original_observations_sha256=signature(suite.originals), public_groups=groups,
                  original_source_sha256=dict(**W790A["SOURCE_IDS"], windows_qt5core=file_hash(qt_path)),
                  original_coordinate_basis={"elf": "ELF virtual address", "pe": "RVA from 0x140000000"},
                  original_file_windows=windows, observations=suite.witness, fixture_file_sha256=fixtures,
                  registered_archive_sha256=archive_hash, linked_probe={"sha256": receipt["executable_sha256"],
                      "compiler": receipt["compiler"], "link_arguments": receipt["portable_link_command"]},
                  probe_source_sha256={s: file_hash(ROOT / s) for s in public_sources},
                  observers_sha256={s: file_hash(TOOLS / s) for s in (*ORACLES, "replay-r7-w890-a.py", "replay-r7-w890-d.py")},
                  reproduce={"working_directory": "repository root", "program": "analysis/tools/check-r7-boundary-w790-w890.py",
                             "common_probe": PROBE, "entry_points": ["decodeBoardPanelCapture", "simulateBoardPanelEdit"],
                             "command": "python -B analysis/tools/check-r7-boundary-w790-w890.py --cxx clang++ --archive "
                                        ".tmp-codex/r7-89_int_gui/core/liboctool_core.a --check docs/validation/r7-boundary-w790-w890.json",
                             "inputs": ["dist/octool-linux.zip::octool-linux/octool", "../octool-windows/Tool.exe",
                                        "../octool-windows/Qt5Core.dll"],
                             "requirements": "Python 3.10+ with Unicorn, Capstone, pefile and pyelftools. Byte comparison uses the recorded compiler, flags and registered archive. An additional --probe may use an independent compatible build.",
                             "receipt": "--runtime-receipt FILE records the actual compiler, arguments, archive and probe digests."},
                  scope=[
                      "Healthy original calls use Intel 8086 and the board's GNR observation. The two normal menu routes are run once per edition. Windows W890 additionally opens gnr_tuners. The two registerable panel windows are the motherboard and VRM.",
                      "The four W790 and six W890 primary voltage editors are observed in whole Qt invocations with separate readback values. All voltage setter entries return through in-memory callbacks. Other original editors are blank.",
                      "W790 uses four captured four-byte replies and publishes the resulting four labels together. W890 primary Apply works from six typed getter results. Its six label setters publish in sequence. Physical controller acceptance, timing, persistence and calibration remain unresolved.",
                      "Each public call starts at the supplied capture. Retention tests supply each board's previous readings explicitly and reuse one process across both boards, both windows, rejected inputs and valid reopens.",
                      "Crossed owners, AMD or unknown vendor identities, missing or mistyped selectors, shortened data, edit rejection and partial publication are sent solely to the public software model. For the four selected actions FFFF with GNR clear is accepted by W790; W890 primary and VRM captures require 8086.",
                      "The R6 boundary covered separate load-line and rail windows and the fifth W790 editor. R7 compares the integrated first four W790 and first six W890 editors, their respective VRM windows and all 24 shipped board fixture contracts. The CLI and GUI share these public core functions. This check runs the linked core probe.",
                      "Counts describe top-level observation records. Nested Qt conversions, typed getters, constructor helpers and in-memory transport callbacks are excluded from the top-level count. The separately hashed source windows identify original bytes, including branches outside the chosen paths."
                  ])
    payload = json_bytes(report)
    if args.output:
        args.output.write_bytes(payload)
    else:
        equal(args.check.read_bytes() == payload, True, "byte-identical LF report")
    if args.runtime_receipt:
        receipt.update(report_sha256=digest(payload), verifier_sha256=file_hash(Path(__file__)), counts=counts)
        args.runtime_receipt.write_bytes(json_bytes(receipt))
    print(encoded(counts))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Compare W890's six capture actions with successful fixed ELF/PE panel replays.

--probe takes analysis/tools/r7-trx50-state-probe.cpp linked with the registered
octool_core and cli/json.cpp. Its public board-panel serializer exposes editor
captions as well as field labels. All short, timeout and denied captures go only
to that C++ decoder. No original program is launched.
"""

import argparse
from collections import Counter, defaultdict
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess

import pefile
from unicorn import UC_HOOK_CODE


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
A, B, C, D = [runpy.run_path(str(TOOLS / f"replay-r7-w890-{letter}.py")) for letter in "abcd"]
PE_NUMBERS = runpy.run_path(str(TOOLS / "replay-r7-w790-d.py"))["WindowsQtNumbers"]
EDITIONS = ("linux", "windows")
ROWS = ("vcore", "fivra", "faon", "ehv")


def check(condition, message):
    if not condition:
        raise ValueError(message)


def encode(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def capture(action, **inputs):
    return dict(schema=1, board="w890", pci_vendor=0x8086, gnr_sp=True, action=action, inputs=inputs)


def prior(names):
    return {name: "prior-" + name for name in names}


def strings(values):
    return list(map(str, values))


class Suite:
    def __init__(self):
        self.cases = []
        self.first = {}
        self.counts = Counter()
        self.witness = {}
        self.bindings = {}

    def add(self, name, os, cap, *, display=None, raw=None, captions=None, edits=None, edit_captions=None,
            order=(), absent=(), overrides=None, mock=False, rejected=False):
        expected = {}
        for kind, fields in (("display", display), ("raw", raw), ("caption", captions), ("edit", edits),
                             ("editor_caption", edit_captions)):
            for key, val in (fields or {}).items():
                expected[kind + "/" + key] = str(val)
        row = dict(name=name, os=os, cap=cap, expected=expected, order=list(order), absent=list(absent),
                   editor_order=list(edits) if edits is not None else None,
                   overrides=overrides, mock=mock, rejected=rejected)
        self.cases.append(row)
        if not mock:
            self.first.setdefault((cap["action"], os), row)

    def compare(self, probe):
        lines = [encode(c["cap"]) + "\n" + encode(c["overrides"]) for c in self.cases]
        run = subprocess.run([str(probe.resolve())], input="\n".join(lines) + "\n", encoding="utf-8",
                             capture_output=True, timeout=120, check=True)
        outputs = run.stdout.splitlines()
        check(len(outputs) == len(lines), "C++ response count")
        groups, normal = defaultdict(list), defaultdict(dict)
        for row, line, output in zip(self.cases, lines, outputs, strict=True):
            name, os, action = row["name"], row["os"], row["cap"]["action"]
            got = json.loads(output)
            verified = {}

            def equal(key, observed, expected):
                check(observed == expected, f"{name}/{os}/{key}: actual {observed!r}, expected {expected!r}")
                verified[key] = observed

            if row["rejected"]:
                equal("rejected", got["error"] != 0, True)
                equal("fields", got["fields"], [])
                equal("editors", got["editors"], [])
            else:
                equal("error", got["error"], 0)
                equal("panel", got["panel"], "w890_vrm_module" if action == "vrm-rail-refresh" else "w890_mb")
                ids = [f[0] for f in got["fields"]]
                equal("unique_controls", len(set(ids)), len(ids))
                full = {"order": ids, "panel": got["panel"], "editor_order": [e[0] for e in got["editors"]]}
                for key, label, raw, display, visible in got["fields"]:
                    for kind, value in (("raw", raw), ("display", display), ("visible", visible), ("caption", label)):
                        full[kind + "/" + key] = value
                for key, label, value, minimum, maximum in got["editors"]:
                    full["edit/" + key], full["editor_caption/" + key] = value, label
                    full["editor_range/" + key] = [minimum, maximum]
                if not action.endswith("apply") or row["editor_order"] is not None:
                    equal("editor_order", full["editor_order"], row["editor_order"] or [])
                    for key in full["editor_order"]:
                        equal("free_text/" + key, full["editor_range/" + key], [-1, -1])
                for key, val in row["expected"].items():
                    equal(key, full.get(key), val)
                if row["order"]:
                    equal("publication_order", [k for k in ids if k in row["order"]], row["order"])
                for key in row["absent"]:
                    equal("absent/" + key, key in ids, False)
                if not row["mock"]:
                    check(os not in normal[(action, name)], "duplicate source case")
                    normal[action, name][os] = full
            basis = "bounded_model_only" if row["mock"] else "completed_original"
            groups[action, basis].append([name, os, sha(line.encode()), sha(encode(verified).encode()), len(verified)])

        agreements, differences, compared = Counter(), defaultdict(Counter), Counter()
        for (action, name), pair in normal.items():
            elf, pe = [pair[os] for os in EDITIONS]
            check(elf.keys() == pe.keys(), name + ": different sets of output fields")
            delta = {k for k in elf if elf[k] != pe[k]}
            allowed = set()
            if action in ("board-vcore1-refresh", "vrm-rail-refresh"):
                allowed = {"display/original_os", "raw/original_os"}
            elif action == "board-ec-rails-refresh":
                allowed = {k + "/" + f for k in ("display", "raw") for f in ("source_build", "selector_writes")}
            elif action == "board-voltage-apply":
                allowed = {"caption/" + f for f in ("label_10", "label_10_readback", "lineEdit_3",
                                                       "lineEdit_3_parsed", "lineEdit_3_first") if "caption/" + f in elf}
                allowed.add("editor_caption/lineEdit_3")
            check(delta == allowed, f"{name}: unexpected paired field differences {sorted(delta ^ allowed)}")
            agreements[action] += len(elf) - len(delta)
            differences[action].update(delta)
            compared[action] += 1
        joined = []
        for os in EDITIONS:
            board = normal["board-vcore1-refresh", "independent/40"][os]
            apply = normal["board-voltage-apply", "voltage-00"][os]
            for name in D["LABELS"]:
                check(board["display/" + name] == apply["display/" + name], os + " joined board readback " + name)
                joined.append([os, name, board["display/" + name]])
        summary = [dict(action=a, basis=b, model_runs=len(rows), model_assertions=sum(r[4] for r in rows),
                        cases_and_verified_outputs_sha256=sha(encode(rows).encode())) for (a, b), rows in sorted(groups.items())]
        pairs = [dict(action=a, paired_cases=compared[a], equal_output_items=agreements[a],
                      differing_output_items=dict(sorted(differences[a].items()))) for a in sorted(compared)]
        source_assertions = sum(row["model_assertions"] for row in summary if row["basis"] == "completed_original")
        model_assertions = sum(row["model_assertions"] for row in summary if row["basis"] == "bounded_model_only")
        return dict(groups=summary, edition_comparisons=pairs, board_refresh_and_apply_readback=joined, counts=dict(
            source_backed_cpp_runs=sum(len(p) for p in normal.values()), paired_healthy_scenarios=len(normal),
            model_only_cpp_runs=sum(c["mock"] for c in self.cases), expected_rejections=sum(c["rejected"] for c in self.cases),
            total_cpp_runs=len(lines), cpp_assertions=source_assertions + model_assertions,
            source_backed_cpp_assertions=source_assertions, model_only_cpp_assertions=model_assertions,
            additional_full_output_edition_comparisons=len(normal), cross_action_display_comparisons=len(joined)))


class WindowsGeneral(PE_NUMBERS):
    """Extend the finite-clock Qt replay with the CRT operations used for small rail values."""

    def __init__(self, path):
        super().__init__(path)
        with pefile.PE(data=path.read_bytes(), fast_load=True) as image:
            image.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]])
            entry, = [func for library in image.DIRECTORY_ENTRY_IMPORT for func in library.imports
                      if library.dll.lower() == b"vcruntime140.dll" and func.name == b"memset"]
        stub = 0x60201000
        self.cpu.mem_write(entry.address, struct.pack("<Q", stub))
        self.cpu.mem_write(stub, b"\xc3")
        self.cpu.hook_add(UC_HOOK_CODE, self.crt, "memset", begin=stub, end=stub)

    def crt(self, cpu, pc, size, name):
        if name == "_dtest" and self.qword(self.get("rcx")) & ((1 << 63) - 1) == 0:
            self.imports[name] += 1
            self.put("eax", 0)
        elif name == "memset":
            address, value, length = (self.get(k) for k in ("rcx", "rdx", "r8"))
            permitted = [(0x60210000, self.stack + 8 - 0x60210000), *self.allocations.items()]
            check(0 <= length <= 4096 and any(a <= address <= address + length <= a + n for a, n in permitted),
                  "Qt formatting CRT fill outside its private stack or allocations")
            if length:
                cpu.mem_write(address, bytes([value & 255]) * length)
            self.imports[name] += 1
            self.put("rax", address)
        else:
            super().crt(cpu, pc, size, name)


class WindowsPanel(A["Win"]):
    """Use the same pinned Qt5Core integer and double formatters as the Windows GUI."""

    def callback(self, cpu, address, size, user):
        slot = self.ports[address]
        if slot not in (0xf87718, 0xf875f0):
            return super().callback(cpu, address, size, user)
        dest = self.reg("rcx")
        if slot == 0xf87718:
            check(self.reg("r8d") == 10, "PE integer formatting radix")
            value = A["W"].signed32(self.reg("rdx"))
            self.strings[dest] = self.decimal.format(value)
        else:
            check((self.reg("r8b"), self.reg("r9d")) == (ord("g"), 6), "PE general format")
            bits = self.reg("xmm1") & ((1 << 64) - 1)
            value = struct.unpack("<d", struct.pack("<Q", bits))[0]
            self.strings[dest] = self.general.format(value)
            self.format_calls += 1
        self.reg("rax", dest)


def track_a(suite, elf_path, pe_path, qt_path, decimals):
    w, r6 = A["W"], A["R6"]
    read = w.elf_reader(elf_path)
    pe = A["PM"]["Image"](pe_path, A["PM"]["PE_SHA"])

    def pe_read(address, size):
        return pe.read(A["BASE"] + address, size)

    board_code = w.instruction_fixture(read, {k: (a, a + n) for k, (a, n) in A["ELF_VOLT"].items()})
    ctor = w.instruction_fixture(read, A["A6"]["probe"]["SPANS"])
    board_pe = A["reader_chunks"](pe, {**A["VOLTS_WIN"], **A["GATE_WIN"], **A["PROBE_WIN"]})
    rail_code, _ = A["rail_return_fixture"](read)
    rail_ctor = w.instruction_fixture(read, r6["BIND"])
    rail_pe = A["reader_chunks"](pe, {**A["RAILS_WIN"], **A["GATE_WIN"]})
    board_names = A["validate_bindings"](read, pe_read)
    names = {os: {int(row["member"], 16): row["object"] for row in board_names[key]}
             for os, key in zip(EDITIONS, ("elf", "pe"), strict=True)}
    rail_names = {"linux": A["rail_bindings"](read, 0xa41950, 24423, "rbp", "r15"),
                  "windows": A["rail_bindings"](pe_read, 0xd6efd0, 0x5724, "rsi", "rbx")}
    suite.bindings["A"] = {os: dict(board_labels=len(names[os]), rail_controls=len(rail_names[os])) for os in EDITIONS}
    windows_general = WindowsGeneral(qt_path)
    elf_general = w.qt_module.QtGeneralNumber(elf_path)
    pe_objects = {m: r6["pe_controller_images"](pe, m) for m in (0xf7, 0xf8)}
    suite.counts["A/windows/four_controller_constructor_sequences"] = len(pe_objects)
    scenarios = (("same-code", [0xf080] * 6), ("independent", [0xa080, 0xb083, 0xc09b, 0xd081, 0xe095, 0xf09c]),
                 ("zero-code", [0x107d, 0x207e, 0x3000, 0x408c, 0x508b, 0x6088]))
    for status in (0x40, 0xe1):
        objects = A["construct_elf"](ctor, read, status)
        suite.counts["A/linux/board_constructor_sequences"] += 1
        for tag, words in scenarios:
            trace = A["board_trace"](status == 0x40, words)
            for os in EDITIONS:
                observation = A["Transcript"](trace)
                if os == "linux":
                    m = A["ELFBoard"](board_code, read, objects, True, observation)
                    check(m.run("motherboard", instruction_limit=40000)["outcome"] == "returned", "ELF board return")
                else:
                    m = WindowsPanel(board_pe, A["windows_ports"](A["BOARD"]), pe_objects[0xf7], observation,
                                     A["BOARD"], True)
                    m.decimal = decimals[os]
                    m.board_probe(status)
                    suite.counts["A/windows/board_probe_entries"] += 1
                    m.run()
                published = {names[os][off]: text for off, text in observation.published if off in names[os]}
                measured = [int.from_bytes(bytes(d[2:]), "little") for d in observation.block_bytes]
                check(len(published) == len(measured) == 6 and observation.seen == len(trace) == 36, "whole board capture")
                check(list(published.values()) == [decimals[os].format(v) for v in observation.returned], "original Qt mV text")
                suite.counts[f"A/{os}/board_refresh_entries"] += 1
                cap = capture("board-vcore1-refresh", original_os=os, b4_probe_status=status,
                              prior_labels=prior(published), refresh_trace=trace)
                raw = dict(zip(published, measured, strict=True))
                raw.update(observed_words=",".join(strings(measured)), returned_mv=",".join(strings(observation.returned)),
                           voltage_transfers=observation.seen, later_getters_returned=observation.late_calls,
                           qt_setters=len(observation.published), ec_gate=observation.gate, refresh_outcome="returned",
                           first_address=trace[7]["address"], second_address=trace[19]["address"])
                suite.add(f"{tag}/{status:02x}", os, cap, display=published, raw=raw, order=published)
                if tag == "independent" and status == 0x40:
                    suite.witness.setdefault("board_readback_mv", {})[os] = published
    for mode in pe_objects:
        objs = r6["controller_images"](rail_ctor, read, mode)
        suite.counts["A/linux/rail_constructor_sequences"] += 1
        for variant in (0, 1, 3):
            trace = A["full_rail_trace"](variant)
            for os in EDITIONS:
                if os == "linux":
                    m = A["ELFRail"](rail_code, read, None, elf_general, objs, "vcore", (), (), trace, {}, ())
                    m.setter_sites = []
                    check(m.run("rail-refresh", instruction_limit=50000)["outcome"] == "returned", "ELF rail return")
                    events = [(r6["OFFSETS"][rail][index], value) for rail, index, value in m.published]
                    seen, readers = m.count, m.reader_calls
                else:
                    obs = A["Transcript"](trace)
                    m = WindowsPanel(rail_pe, A["windows_ports"](A["RAIL"]), pe_objects[mode], obs, A["RAIL"])
                    m.decimal, m.general, m.format_calls = decimals[os], windows_general, 0
                    m.run()
                    suite.counts["A/windows/Qt_general_format_invocations"] += m.format_calls
                    events, seen, readers = obs.published, obs.seen, obs.readers_entered
                order = [rail_names[os][offset][0] for offset, _ in events]
                check(len(order) == 42 and seen == len(trace) == 76, "whole independent rail window")
                display, raw = {}, {}
                for control, (_, value) in zip(order, events, strict=True):
                    (raw if control.startswith("comboBox") else display)[control] = value
                raw.update(rail_published=len(events), rail_readers_entered=len(readers), rail_refresh_transfers=seen,
                           rail_gate_after_refresh=trace[-1]["value"], rail_outcome="refreshed")
                cap = capture("vrm-rail-refresh", original_os=os, mode_reply_at_80=mode,
                              refresh_modes=[0x99, 0x98, 0x99, 0x99, 0x98], refresh_trace=trace)
                suite.add(f"rail/{mode:02x}/{variant}", os, cap, display=display, raw=raw, order=order)
                suite.counts[f"A/{os}/rail_refresh_entries"] += 1
                if mode == 0xf7 and variant == 0:
                    suite.witness.setdefault("rail_window", {})[os] = dict(setter_count=len(order),
                        ordered_setter_values_sha256=sha(encode(list(zip(order, (v for _, v in events)))).encode()),
                        first_seven=[[key, value] for key, (_, value) in zip(order[:7], events[:7])])


def track_b(suite, os, image, spec, decimal):
    machine = B["BoardRefresh"](image, spec, decimal)
    bindings, _ = B["bindings"](image, spec)
    labels = [b["object_name"] for b in bindings]
    captions = {b["object_name"]: b["caption"] for b in bindings}
    suite.bindings.setdefault("B", {})[os] = len(bindings)
    for sample in range(16):
        raw = [((sample * 17 + j * 39) & 255) for j in range(5)]
        if sample < 2:
            raw = [0, 0x80, 0x81, 1, 0x7f] if sample == 0 else [0xff, 0x7f, 0x80, 0, 0x81]
        case = B["sample"](f"ec-{sample:02d}", raw)
        case["statuses"] = [[0] * ((sample + j) % 3) + [0x80] for j in range(5)]
        saved = prior(labels)
        obs = machine.run(case, list(saved.values()))
        check(obs["boundary"] == "returned", "EC completion")
        reads = [dict(label=label, address=tx["address"], command=tx["command"], status=tx["polls"], data_reg4=tx["data"])
                 for label, tx in zip(labels, obs["transactions"], strict=True)]
        cap = capture("board-ec-rails-refresh", source_build=os + "-1506", prior_labels=saved, reads=reads)
        display = dict(zip(labels, obs["display_in_read_order"], strict=True))
        values = dict(zip(labels, obs["returned"], strict=True))
        display["staged"] = " ".join(strings(obs["staged"]))
        for label, tx in zip(labels, obs["transactions"], strict=True):
            values[label + "_poll"] = f"launches={tx['launches']} polls={len(tx['polls'])} delays={tx['delays']}"
        selectors = sum(pair == [255, 0] for tx in obs["transactions"] for pair in tx["writes"])
        values.update(staged=" ".join(strings(obs["returned"])), selector_writes=selectors,
                      ec_byte_returns=len(obs["returned"]), vrm_getter_calls=obs["getter_calls"],
                      vrm_getter_returns=obs["getter_returns"], qt_setters=obs["qt_setters"], outcome=obs["boundary"])
        suite.add(case["name"], os, cap, display=display, raw=values, captions=captions, order=obs["rail_setters"])
        suite.counts[f"B/{os}/board_refresh_entries"] += 1
        suite.counts[f"B/{os}/EC_byte_helpers_returned"] += len(obs["returned"])
        if sample == 0:
            suite.witness.setdefault("EC_signed_bytes", {})[os] = dict(raw=raw, display_in_read_order=obs["display_in_read_order"],
                publication_order=obs["rail_setters"], explicit_bank_selector_writes=selectors)


def track_c(suite, os, image, spec, parser, decimal):
    machine = C["Board"](image, spec, parser, decimal)
    objects = {alt: machine.controller(alt) for alt in (False, True)}
    suite.counts[f"C/{os}/controller_constructor_sequences"] += len(objects)
    labels, editors = C["LABELS"], C["EDITS"]
    for index in range(14):
        apply = index < 10
        first = [str(1 + (index + 3 * j) % 8) if apply else "" for j in range(4)]
        if index == 8:
            first = ["", "2", "", "4"]
        if index == 9:
            first = [""] * 4
        second = list(first)
        if index == 6:
            second[2] = "  +04 "
        alt, gnr = bool(index & 1), index % 3 == 0
        codes = [89, 75, 52, 36, 50, 74, 90, 11]
        raw = [codes[(index + j * 3) % len(codes)] for j in range(4)]
        word28 = (0xc83d, 0xc853, 0xc831)[index % 3]
        if index in (10, 11):
            raw[0], word28 = 5, (0xd012, 0xd013)[index - 10]
        case = C["sample"](f"loadline-{index:02d}", action="apply" if apply else "refresh", gnr=gnr,
                           alternate=alt, raw=raw, word28=word28, edits=first, second_edits=second)
        obs = machine.run(case, objects[alt])
        check(obs["boundary"] == "returned", "completed load-line action")
        reads = {k: {} for k in ROWS}
        values, raw_fields, descriptors = {}, {}, dict(zip(labels, C["CAPTIONS"], strict=True))
        targets = {}
        for phase, i, op, *args in obs["exchanges"]:
            key = ROWS[i]
            if op == "page":
                address, page = args
                targets[key] = f"{C['CAPTIONS'][i]} / {address:#04x} page {page}"
            elif phase == "read" and op == "read_word":
                reads[key]["word28"] = args[-1]
                if "cd_reply" in reads[key]:
                    raw_fields["vcore_secondary_word28"] = args[-1]
                    values["vcore_secondary_word28"] = obs["returns"][i]
                    row_ops = [event for event in obs["exchanges"] if event[:2] == ["read", i]]
                    restored = row_ops[-1][2:] == ["gate", 2]
                    raw_fields["vcore_secondary_gate"] = 2 if restored else 0
                else:
                    raw_fields[key + "_word28_read"] = args[-1]
                    raw_fields[labels[i]] = args[-1]
            elif phase == "read" and op == "read_block":
                data = bytes.fromhex(args[-1])
                code = int.from_bytes(data[2:], "little")
                reads[key]["cd_reply"] = list(data)
                raw_fields[key + "_cd_read"] = data.hex()
                raw_fields[labels[i]] = values[key + "_cd_read"] = code
            elif phase == "apply" and op == "word":
                values[key + "_word28_write"] = args[-1]
                descriptors[key + "_word28_write"] = targets[key] + " / normalized word 0x28"
            elif phase == "apply" and op == "block" and args[-1] != "00000000":
                values[key + "_cd_write"] = int.from_bytes(bytes.fromhex(args[-1])[2:], "little")
                descriptors[key + "_cd_write"] = targets[key] + " / normalized CD code"
        values.update(zip(labels, obs["displayed"], strict=True))
        values["staged_levels"] = " ".join(strings(obs["returns"]))
        raw_fields.update(qt_setters=obs["setters"], outcome=obs["boundary"])
        for i, slope in obs["scaled"]:
            values[ROWS[i] + "_cd_slope"] = format(slope, ".10g")
        cap = capture("board-loadline-" + case["action"], source_build=os + "-1506", controller_gnr=gnr,
                      b4_probe_status=0x40 if alt else 0xe1, prior_labels=prior(labels), readbacks=reads)
        edits, absent, overrides = {}, [], None
        if apply:
            check(len(obs["notice"]) == 2, "load-line information dialog")
            values["pushButton_2"] = obs["notice"][1]
            edits = dict(zip(editors, second, strict=True))
            cap["inputs"]["edits"] = dict(zip(editors, first, strict=True))
            if first != second:
                cap["inputs"]["second_edits"] = {editors[2]: second[2]}
            if index == 4:
                overrides = {editors[1]: first[1]}
                cap["inputs"]["edits"][editors[1]] = "1"
            for i, argument in obs["requested"]:
                values[editors[i]] = argument
            absent = [editor for i, editor in enumerate(editors) if i not in {j for j, _ in obs["requested"]}]
        suite.add(case["name"], os, cap, display=values, raw=raw_fields, captions=descriptors, edits=edits,
                  edit_captions=dict(zip(editors, C["CAPTIONS"], strict=True)) if apply else {},
                  order=labels, absent=absent, overrides=overrides)
        suite.counts[f"C/{os}/" + ("button_entries" if apply else "direct_refresh_entries")] += 1
        suite.counts[f"C/{os}/loadline_getter_returns"] += len(obs["returns"])
        suite.counts[f"C/{os}/ordinary_level_requests"] += len(obs["requested"])
        if index in (1, 10, 11):
            suite.witness.setdefault(case["name"], {})[os] = dict(requested=obs["requested"], levels=obs["returns"],
                displayed=obs["displayed"], secondary_word28=raw_fields.get("vcore_secondary_word28"),
                secondary_gate=raw_fields.get("vcore_secondary_gate"))


def track_d(suite, os, image, spec, parser, decimal):
    machine = D["Panel"](image, spec, parser, decimal)
    machine.translate()
    suite.counts[f"D/{os}/form_translation_entries"] += 1
    editors, labels = D["EDITS"], D["LABELS"]
    captions = {label: machine.captions[offset][0] for label, offset in zip(labels, spec["labels"], strict=True)}
    for index, mask in enumerate((63, 0, 1, 2, 4, 8, 16, 32, 21, 42, 63, 63)):
        first = [text if mask & (1 << i) else "" for i, text in enumerate(D["NORMAL"])]
        second = list(first)
        if index == 10:
            second = ["  +01773 ", "1781", "1002", "1793", "1097", "1111"]
        reads = [int(suite.witness["board_readback_mv"][os][key]) for key in labels] if index == 0 else [
            mv + index for mv in D["READS"]]
        case = D["sample"](f"voltage-{index:02d}", first=first, second=second, readback=reads)
        obs = machine.run(case)
        check(obs["boundary"] == "returned", "complete voltage button action")
        cap = capture("board-voltage-apply", source_build=os + "-1506", edits=dict(zip(editors, first, strict=True)),
                      prior_labels=dict(zip(labels, case["prior"], strict=True)), readback_mv=dict(zip(labels, reads, strict=True)))
        if second != first:
            cap["inputs"]["second_edits"] = dict(zip(editors, second, strict=True))
        overrides = None
        if index == 11:
            overrides = {editors[0]: first[0], editors[2]: first[2]}
            cap["inputs"]["edits"].update({editors[0]: "1700", editors[2]: "1000"})
        counts = Counter(event[0] for event in obs["events"])
        display, descriptions, raw = {}, dict(captions), {}
        issued, order = [], []
        for event in obs["events"]:
            if event[0] == "request":
                _, edit, owner, method, value = event
                display[edit] = value
                raw[edit] = second[editors.index(edit)]
                descriptions[edit] = f"{captions[labels[editors.index(edit)]]} request (mV) / {method} / parent {owner}"
                issued.append(edit)
            elif event[0] == "parse":
                display[event[1] + "_parsed"] = event[2]
            elif event[0] == "notice":
                descriptions["pushButton"], display["pushButton"] = event[1:]
            elif event[0] == "publish":
                key, value = event[1:]
                raw[key] = display[key] = display[key + "_readback"] = value
                order.append(key)
        raw.update(qt_setters=obs["setters"], ec_reads=counts["byte-read"], typed_getter_entries=counts["getter"],
                   typed_getter_returns=counts["getter"], outcome=obs["boundary"])
        suite.add(case["name"], os, cap, display=display, raw=raw, captions=descriptions,
                  edits=dict(zip(editors, second, strict=True)), order=[*issued, "pushButton", *order],
                  edit_captions={edit: captions[label] for edit, label in zip(editors, labels, strict=True)},
                  absent=[editor for editor in editors if editor not in issued], overrides=overrides)
        suite.counts[f"D/{os}/router_button_entries"] += 1
        suite.counts[f"D/{os}/ordinary_voltage_requests"] += len(issued)
        suite.counts[f"D/{os}/QString_toUInt_invocations"] += counts["parse"]
        if index in (0, 1):
            suite.witness.setdefault(case["name"], {})[os] = dict(captions=captions, requested_mv={k: display[k] for k in issued},
                readback_mv=obs["display"], notice=display["pushButton"], qt_setters=obs["setters"])


def model_only(suite):
    for (action, os), good in suite.first.items():
        def fixture():
            return deepcopy(good["cap"])

        def add(name, cap, **expected):
            suite.add(name, os, cap, mock=True, **expected)

        invalid = fixture()
        edition = "original_os" if "original_os" in invalid["inputs"] else "source_build"
        invalid["inputs"][edition] = "unrecorded"
        add("unknown edition", invalid, rejected=True)
        wrong = fixture()
        wrong["pci_vendor"] = 0x1022
        add("wrong board identity", wrong, rejected=True)
        cap = fixture()
        data = cap["inputs"]
        if action == "board-vcore1-refresh":
            data["refresh_trace"] = data["refresh_trace"][:3]
            add("board prefix", cap, display=data["prior_labels"], raw=dict(qt_setters=0, voltage_transfers=3,
                refresh_outcome="before-read-block", ec_gate=0))
            short = fixture()
            short["inputs"]["refresh_trace"][3]["bytes"] = [1, 2]
            add("short board reply", short, rejected=True)
        elif action == "vrm-rail-refresh":
            order = good["order"]
            data["prior_controls"] = prior(order)
            data["refresh_trace"] = data["refresh_trace"][:14]
            display = {k: data["prior_controls"][k] for k in order[7:]}
            raw = dict(rail_published=7, rail_refresh_transfers=14, rail_outcome="capture-ended")
            for k in order[:7]:
                if "display/" + k in good["expected"]:
                    display[k] = good["expected"]["display/" + k]
                else:
                    raw[k] = good["expected"]["raw/" + k]
            add("rail group then missing next reply", cap, display=display, raw=raw, order=order[:7])
            short = fixture()
            event = next(e for e in short["inputs"]["refresh_trace"] if e["op"] == "read-block")
            event["bytes"] = [1, 2]
            add("short rail reply", short, rejected=True)
        elif action == "board-ec-rails-refresh":
            data["reads"] = data["reads"][:1]
            first = data["reads"][0]
            first.update(status=[0] * 52, data_reg4=None)
            add("bounded busy timeout without data", cap, display=data["prior_labels"],
                raw={"outcome": "capture-ended-at-data", "ec_byte_returns": 0, "qt_setters": 0,
                     first["label"] + "_poll": "launches=1 polls=52 delays=51"})
            missing = fixture()
            missing["inputs"]["reads"] = []
            add("no complete EC reply", missing, display=data["prior_labels"], raw=dict(qt_setters=0, ec_byte_returns=0))
        elif action in ("board-loadline-apply", "board-loadline-refresh"):
            data["before_final_ocp_return"] = True
            add("last getter pending", cap, display=data["prior_labels"], raw=dict(qt_setters=0, outcome="before-final-OCP-return"))
            short = fixture()
            short["inputs"]["readbacks"]["fivra"]["cd_reply"] = [1, 2]
            add("short load-line reply", short, rejected=True)
        elif action == "board-voltage-apply":
            data["before_getter_return"] = 3
            data["readback_mv"] = {k: data["readback_mv"][k] for k in D["LABELS"][:2]}
            add("two voltage getters then pending", cap, display=data["prior_labels"],
                raw=dict(qt_setters=0, typed_getter_entries=3, typed_getter_returns=2, outcome="getter-2"))
            denied = fixture()
            add("unlisted editor", denied, overrides={"extraEditor": "1"}, rejected=True)
        if not action.endswith("apply"):
            add("read-only editor denied", fixture(), overrides={"lineEdit": "1"}, rejected=True)
        again = deepcopy(good)
        again.update(name="reopen original after bounded cases", mock=True)
        suite.cases.append(again)


def original_sources(images, qt):
    sources = {}
    for os, src in images.items():
        b, c, d = (r["ELF" if os == "linux" else "PE"] for r in (B, C, D))
        start, end = d["router"]
        voltage, limit = d["apply"]
        translate, until = d["translate"]
        ranges = {"motherboard refresh": b["panel"], "board EC byte": b["byte"],
                  "independent VRM window refresh": (0xa479d0, 4635) if os == "linux" else (0xd6d570, 0xc13),
                  "load-line apply": c["spans"]["button"], "voltage apply router": (start, end - start),
                  "voltage edit branch range": (voltage, limit - voltage), "form translation": (translate, until - translate)}
        anchors = {name: dict(rva=hex(address), length=size, sha256=sha(src.read(address, size)))
                   for name, (address, size) in ranges.items()}
        sources[os] = dict(sha256=sha(src.data), base=hex(src.base), function_or_slice_anchors=anchors)
    sources["windows_qt5core"] = dict(sha256=sha(qt.read_bytes()), general_double_export="0xaed40",
                                      unsigned_parser_export="0xb68a0")
    return sources


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--probe", required=True, type=Path)
    ap.add_argument("--elf", type=Path)
    ap.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    ap.add_argument("--windows", type=Path, default=ROOT.parent / "octool-windows/Tool.exe")
    ap.add_argument("--qt-core", type=Path)
    ap.add_argument("--scratch", type=Path, default=ROOT / ".tmp-codex/r7-71_v_w890ed/tmp")
    dest = ap.add_mutually_exclusive_group()
    dest.add_argument("--output", type=Path)
    dest.add_argument("--check", type=Path)
    args = ap.parse_args()
    check(__debug__, "Run with Python assertions enabled")
    qt = args.qt_core or args.windows.with_name("Qt5Core.dll")
    suite = Suite()
    with B["reference_elf"](args) as elf_path:
        images = {"linux": D["Source"]("elf", elf_path.read_bytes()),
                  "windows": D["Source"]("windows", args.windows.read_bytes())}
        decimals = {"linux": B["ElfDecimalNumber"](elf_path), "windows": B["PeDecimalNumber"](qt)}
        sources = original_sources(images, qt)
        sources["windows_qt5core"]["integer_export"] = hex(decimals["windows"].rva)
        track_a(suite, elf_path, args.windows, qt, decimals)
        for os, src in images.items():
            key = "ELF" if os == "linux" else "PE"
            parser = C["QT"]["OriginalQt"](elf_path) if os == "linux" else C["WIN_PARSER"](qt)
            track_b(suite, os, src, B[key], decimals[os])
            track_c(suite, os, src, C[key], parser, decimals[os])
            track_d(suite, os, src, D[key], parser, decimals[os])
            suite.counts[os + "/distinct_signed_decimal_formatter_calls"] = len(decimals[os].rendered)
    check(len(suite.first) == 12, "both editions must supply all six original actions")
    model_only(suite)
    measured = suite.compare(args.probe)
    total_anchors = sum(len(sources[os]["function_or_slice_anchors"]) for os in EDITIONS)
    report = dict(schema="octool.r7.w890.edition.v1", platform="W890", track="edition differential", status="passed",
        baseline="ef08469", hardware_accessed=False, actions=sorted({action for action, _ in suite.first}),
        probe_interface="decodeBoardPanelCapture and simulateBoardPanelEdit via the board result serializer in r7-trx50-state-probe.cpp",
        routing_evidence="The original comparison build uses the baseline public parser with the six new registrations staged in a private copy of board_panel.cpp. A build with the integrated registry can run --check against the same report. Packaged GUI and CLI acceptance is a separate check.",
        sources=sources, original_entry_and_nested_counts=dict(sorted(suite.counts.items())),
        source_only_count_definition="Fourteen separately hashed panel/helper byte windows. Qt widget bindings are listed separately. The source runs below are counted by invocation and need not visit every byte in a hash range.",
        hashed_function_or_slice_anchors=total_anchors, verified_static_widget_bindings=suite.bindings,
        original_execution="Every positive input runs the corresponding pinned ELF or PE code to return before the public C++ comparison. The six actions use in-memory fixed callbacks. The independent PE rail path uses its packaged Qt5Core general double formatter, including the six-digit precision from the original caller.",
        edition_findings=[
            "The six board getter values and 42 independent VRM setter requests agree in name, order and value. VCore1 page zero of the shared controller scales differently from its page one on the GNR route.",
            "Both editions read five EC rails, stage signed-magnitude adjustments, and emit the labels in the same order after fourteen VRM getter returns. The PE issues one explicit bank-zero selector write per EC reader. The ELF supplies its bank as a helper argument.",
            "Load-line requests, independent raw readbacks, getter levels and four label values agree. The selected ordinary non-GNR A0 low-code cases execute the additional word read and distinguish its two returns.",
            "Both primary voltage buttons preserve six typed routes and independently refresh the six labels, including a joint blank Apply. The third original form caption is FAON_1.0v_In on Linux and FAON_0.77v_In on Windows. The C++ edit and readback captions preserve that difference."],
        limits=["Fixed 1506 software observations. The supplied controller selection, numeric responses and Qt widget objects are synthetic. The low-code load-line cases set the captured controller GNR flag to false. Electrical calibration, device acceptance, physical writes and persistence were not measured.",
                "The independent VRM comparison checks QComboBox setter indices. The eventual rendered choice after an out-of-range index, signal delivery and full window painting are unresolved.",
                "For the board voltage action the source stops at typed helper callbacks and uses independent readback returns. Later direct-EC edits are blank. This comparison uses ordinary decimal editor values.",
                "Only the new bounded C++ model receives the short, denied and timeout captures. Those cases provide no original-program error-recovery evidence."],
        examples=suite.witness, **measured)
    rendered = (json.dumps(report, indent=2, ensure_ascii=False) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(rendered)
    elif args.check:
        check(rendered == args.check.read_bytes(), "W890 edition evidence or its canonical UTF-8/LF representation changed")
    print(encode(report["counts"]))


if __name__ == "__main__":
    main()

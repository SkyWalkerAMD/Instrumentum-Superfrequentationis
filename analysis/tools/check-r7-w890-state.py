#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check W890 publication/retention through the generated C++ board capture and edit APIs.

Link analysis/tools/r6-workstation-boundary-probe.cpp and cli/json.cpp with the
registered octool_core (include gui/core and cli). Run this script with --probe
PATH and, optionally, --check docs/validation/r7-w890-state.json.
"""
import argparse
import hashlib
import json
import subprocess
from collections import Counter, defaultdict
from copy import deepcopy
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "analysis" / "fixtures"
REPORTS = ROOT / "docs" / "validation"
EDITIONS = ("linux", "windows")


def compact(obj):
    return json.dumps(obj, ensure_ascii=True, sort_keys=True, separators=(",", ":"))


def load(path):
    return json.loads(path.read_text(encoding="utf-8"))


def fixture(name):
    return load(FIXTURES / f"r7-w890-{name}.json")


def joined(values, separator=" "):
    return separator.join(map(str, values))


def old_labels(names, tag):
    return {name: f"{tag}/{i}/{name}" for i, name in enumerate(names)}


class Run:
    def __init__(self, executable):
        self.process = subprocess.Popen([str(executable.resolve())], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, text=True, encoding="utf-8")
        self.groups = defaultdict(Counter)
        self.inputs = set()
        self.inputs_digest = hashlib.sha256()
        self.outputs_digest = hashlib.sha256()
        self.examples = {}

    def check(self, category, name, actual, expected):
        if actual != expected:
            raise ValueError(f"{self.name} {name}: got {actual!r}, expected {expected!r}")
        self.counts[category] += 1

    def call(self, group, name, capture, *, edits=None, reject=False):
        self.name = f"{group}/{name}"
        self.counts = self.groups[group]
        line = capture if isinstance(capture, str) else compact(capture)
        if edits is not None:
            line += "\t" + compact(edits)
        payload = (line + "\n").encode("ascii")
        self.inputs.add(hashlib.sha256(payload).digest())
        self.inputs_digest.update(payload)
        self.process.stdin.write(line + "\n")
        self.process.stdin.flush()
        reply = self.process.stdout.readline()
        if not reply:
            raise RuntimeError(f"C++ probe exited during {self.name}")
        result = json.loads(reply)
        self.outputs_digest.update((compact(result) + "\n").encode("ascii"))
        self.counts["model_calls"] += 1
        self.counts["capture_calls" if edits is None else "edit_calls"] += 1
        self.check("result_checks", "error", result["error"], -22 if reject else 0)
        if reject:
            self.counts["rejected"] += 1
            self.check("result_checks", "fields after rejection", result["fields"], [])
            self.check("result_checks", "captions after rejection", result["labels"], [])
            self.check("result_checks", "editors after rejection", result["edits"], {})
            return
        self.counts["accepted"] += 1
        panel = "w890_vrm_module" if capture["action"] == "vrm-rail-refresh" else "w890_mb"
        self.check("result_checks", "panel", result["panel"], panel)
        self.fields = {row[0]: (row[1], row[2], caption)
                       for row, caption in zip(result["fields"], result["labels"], strict=True)}
        self.check("result_checks", "unique field names", len(self.fields), len(result["fields"]))
        self.editors = result["edits"]

    def raw(self, key, expected):
        self.check("raw_comparisons", key, self.fields[key][0], str(expected))

    def display(self, key, expected):
        self.check("display_comparisons", key, self.fields[key][1], str(expected))

    def caption(self, key, expected):
        self.check("caption_comparisons", key, self.fields[key][2], expected)

    def order(self, names, expected):
        self.check("order_comparisons", "ordered fields", [k for k in self.fields if k in names], list(expected))

    def absent(self, key):
        self.check("presence_checks", key, key in self.fields, False)

    def editor(self, key, expected):
        self.check("editor_comparisons", key, self.editors[key], expected)

    def labels(self, names, new_raw, new_display, previous, committed):
        for i, key in enumerate(names):
            self.raw(key, new_raw[i] if key in committed else "")
            self.display(key, new_display[i] if key in committed else previous[key])
        self.order(names, names)

    def sample(self, name, keys):
        self.examples[name] = {key: {"raw": self.fields[key][0], "display": self.fields[key][1]} for key in keys}

    def displayed(self, keys):
        return {key: self.fields[key][1] for key in keys}

    def finish(self):
        self.process.stdin.close()
        tail = self.process.stdout.read()
        if self.process.wait(timeout=20) != 0 or tail:
            raise RuntimeError("Incomplete C++ probe stream")


def board_voltages(run, evidence):
    board = evidence["board"]
    labels = [row["object"] for row in board["bindings"]["elf"]]
    by_name = {row["scenario"]: row for row in board["matched_cases"]}
    previous = old_labels(labels, "previous voltage")
    seed = by_name["code-40-1-0001"]

    def check(os_name, record, limit, actual_prior, expected_prior, group, late=False):
        cap = fixture("a-board-vcore1")
        inp = cap["inputs"]
        words, mv = record["raw_words"], record["returned_mv"]
        trace = deepcopy(board["first_normal"]["transactions"])
        for i, event in enumerate(trace):
            if record["probe_status"] & 31 and "address" in event:
                event["address"] = {0xB0: 0xA4, 0xB4: 0xA8}.get(event["address"], event["address"])
            if event["op"] == "read-block":
                word = words[i // 6]
                event["bytes"][2:] = [word & 255, word >> 8]
        inp.update(original_os=os_name, b4_probe_status=record["probe_status"],
                   prior_labels=actual_prior, refresh_trace=trace[:limit])
        if late:
            inp["late_ocp_cut"] = True
        run.call(group, f"{os_name}-{record['scenario']}-{limit}-{late}", cap)
        complete = limit == len(trace)
        published = complete and not late
        run.labels(labels, words, mv, expected_prior, labels if published else ())
        run.raw("voltage_transfers", limit)
        run.raw("observed_words", joined([words[i // 6] for i, x in enumerate(trace[:limit])
                                          if x["op"] == "read-block"], ","))
        run.raw("returned_mv", joined(mv[:limit // 6], ","))
        run.raw("later_getters_returned", (7 if late else 8) if complete else 0)
        run.raw("qt_setters", 19 if published else 0)
        run.raw("ec_gate", next((x["value"] for x in reversed(trace[:limit]) if x["op"] == "write-ecram"), 2))
        run.display("refresh_outcome", "before-" + trace[limit]["op"] if not complete else
                    ("before-final-ocp" if late else "returned"))
        return run.displayed(labels)

    old = check("linux", seed, 36, previous, previous, "A/independent-old-voltage")
    oracle_old = dict(zip(labels, map(str, seed["returned_mv"])))
    for os_name in EDITIONS:
        for route in ("40", "e1"):
            record = by_name[f"ordered-words-{route}-1"]
            for limit in range(37):
                check(os_name, record, limit, old, oracle_old, "A/board-transfer-prefix")
            check(os_name, record, 36, old, oracle_old, "A/late-ocp")
            if os_name == "linux" and route == "40":
                run.sample("A/all-voltage-reads-old-labels", [*labels, "returned_mv", "qt_setters"])
        for suffix in ("0000", "f000", "0001", "0fff", "ffff"):
            check(os_name, by_name["code-40-1-" + suffix], 36, old, oracle_old, "A/voltage-code-limits")


def rail_window(run, evidence):
    rail = evidence["rail"]
    sites = rail["ordered_setter_sites"]
    keys = [site["object"] for site in sites]
    observed = rail["ordered_setters_by_capture"]
    boundaries = rail["groups"]
    initial = old_labels(keys, "previous rail")

    def check(os_name, variant, limit, actual_prior, expected_prior, group):
        cap = fixture("a-rail-window")
        inp = cap["inputs"]
        trace = inp["refresh_trace"][:limit]
        if variant == 1:
            # The second ordinary reply fixture in replay-r7-w890-a.py, full_rail_trace(1).
            for i, event in enumerate(trace):
                if event["op"] == "read-word":
                    event["value"] += 1
                if event["op"] == "read-block":
                    event["bytes"][2] ^= 1 + (i + 1) % 3
        inp.update(original_os=os_name, refresh_trace=trace, prior_controls=actual_prior)
        run.call(group, f"{os_name}-variant{variant}-{limit}", cap)
        published = max([0] + [b["cumulative_setters"] for b in boundaries if b["completed_events"] <= limit])
        held = sorted(set(expected_prior) - set(keys[:published]))
        run.order(keys, keys[:published] + held)
        for i, key in enumerate(keys):
            if i < published:
                value = observed[str(variant)][i][2]
                if sites[i]["method"] == "setCurrentIndex":
                    run.raw(key, value)
                else:
                    run.display(key, value)
            elif key in expected_prior:
                run.raw(key, expected_prior[key])
                run.display(key, expected_prior[key])
            else:
                run.absent(key)
        gate = next((event["value"] for event in reversed(trace) if event["op"] == "write-ecram"), 2)
        run.raw("rail_gate_after_refresh", gate)
        run.raw("rail_refresh_transfers", limit)
        run.raw("rail_published", published)
        run.raw("rail_readers_entered", 1 + sum(b["completed_events"] <= limit for b in boundaries[:-1]))
        run.display("rail_outcome", "refreshed" if limit == 76 else "capture-ended")

    check("windows", 1, 76, initial, initial, "A/independent-old-rail-window")
    # Prior controls accept strings. Carry each last verified Qt setter argument
    # (combo index or line edit text), without assuming an out-of-range Qt selection.
    old = {k: run.fields[k][0 if s["method"] == "setCurrentIndex" else 1] for k, s in zip(keys, sites)}
    expected = dict(zip(keys, (str(x[2]) for x in observed["1"])))
    for os_name in EDITIONS:
        for limit in range(77):
            check(os_name, 0, limit, old, expected, "A/rail-group-prefix")
            if limit == 38 and os_name == "windows":
                run.sample("A/21-setters-and-unpublished-MC", ["rail_published", "lineEdit", "lineEdit_8", "lineEdit_15"])
        for limit in (0, 13, 37, 51, 75):
            sparse = {"lineEdit_15": "previous MC load line", "comboBox_2": ""}
            check(os_name, 0, limit, sparse, sparse, "A/sparse-prior-controls")


def ec_rails(run, evidence):
    named = {case["name"]: case for case in evidence["named_input_corpus"]}
    for edition in EDITIONS:
        source = evidence["source"]["elf" if edition == "linux" else "windows"]
        rows = source["widget_bindings_in_read_order"]
        names = [r["object_name"] for r in rows]
        order = sorted(range(len(rows)), key=lambda i: rows[i]["qt_ordinal"])
        expected_order = [names[i] for i in order]
        old_obs = source["chained_refreshes"]["prior"]
        old_oracle = dict(zip(names, old_obs["display_in_read_order"]))
        named_observations = {entry["case"]: entry["observed"] for entry in source["named_cases"]}

        def check(group, case, reads, prior, previous, staged, calls, returns, setters, outcome,
                  option=None, polls=None):
            cap = fixture("b-ec-rails-refresh")
            inp = cap["inputs"]
            inp.update(source_build=edition + "-1506", reads=reads, prior_labels=prior)
            if option:
                inp.update(option)
            run.call(group, edition + "-" + case, cap)
            published = [i for i in order if rows[i]["qt_ordinal"] <= setters]
            for i, name in enumerate(names):
                run.raw(name, reads[i]["data_reg4"] if i in published else "")
                run.display(name, staged[i] if i in published else previous[name])
                run.caption(name, rows[i]["caption"])
            run.order(names, expected_order)
            run.raw("staged", joined(r["data_reg4"] for r in reads[:len(staged)]))
            run.display("staged", joined(staged))
            run.raw("ec_byte_returns", len(staged))
            run.raw("vrm_getter_calls", calls)
            run.raw("vrm_getter_returns", returns)
            run.raw("qt_setters", setters)
            run.raw("selector_writes", len(reads) if edition == "windows" else 0)
            run.display("outcome", outcome)
            for i in range(len(reads), len(names)):
                run.absent(names[i] + "_poll")
            for i, t in enumerate(polls or []):
                key = names[i] + "_poll"
                run.raw(key, f"launches={t['launches']} polls={t['polls']} delays={t['delays']}")
                if t["data"] is None:
                    poll_state = "Awaiting data" if outcome == "capture-ended-at-data" else "Awaiting status"
                else:
                    poll_state = "Ready" if reads[i]["status"][-1] & 128 else "Busy limit reached"
                run.display(key, poll_state)

        def make_reads(data, statuses):
            return [dict(label=r["object_name"], address=r["device"], command=r["command"], status=s, data_reg4=v)
                    for r, v, s in zip(rows, data, statuses, strict=True)]

        empty = old_labels(names, "previous EC")
        check("B/independent-old-EC", "previous", make_reads(old_obs["returned"], [[128]] * 5),
              empty, empty, old_obs["staged"], 14, 14, 19, "returned", polls=old_obs["transactions"])
        old = run.displayed(names)
        witness = named["independent-delayed-reads"]
        complete_reads = make_reads(witness["bytes"], witness["statuses"])
        obs = named_observations[witness["name"]]
        for limit in range(6):
            complete = limit == 5
            check("B/byte-return-prefix", str(limit), complete_reads[:limit], old, old_oracle, obs["staged"][:limit],
                  14 if complete else 0, 14 if complete else 0, 19 if complete else 0,
                  "returned" if complete else "capture-ended-before-next-read", polls=obs["transactions"][:limit])
        for i in range(1, 15):
            check("B/getter-prefix", str(i), complete_reads, old, old_oracle, obs["staged"], i, i - 1, 0,
                  "before-getter-return", {"before_vrm_return": i})
        for count in range(19):
            check("B/Qt-setter-prefix", str(count), complete_reads, old, old_oracle, obs["staged"], 14, 14, count,
                  "before-qt-setter", {"after_qt_setters": count})
            if count == 16 and edition == "windows":
                run.sample("B/two-EC-labels-published", [*names, "qt_setters", "staged"])
        for name, inp in named.items():
            if not (name.startswith("observation-ended-at-status") or name.startswith("observation-ended-at-data")
                    or name.startswith("poll-")):
                continue
            sample = named_observations[name]
            tx = sample["transactions"]
            reads = make_reads(inp["bytes"], inp["statuses"])[:len(tx)]
            for row, transaction in zip(reads, tx):
                row["data_reg4"] = transaction["data"]
            check("B/missing-status-data-and-ready-boundaries", name, reads, old, old_oracle, sample["staged"],
                  sample["getter_calls"], sample["getter_returns"], sample["qt_setters"], sample["boundary"], polls=tx)
        for i in range(5):
            for byte in (0, 1, 126, 127, 128, 129, 254, 255):
                data = list(witness["bytes"])
                data[i] = byte
                staged = [r["baseline"] + 10 * (v & 127) * (-1 if v & 128 else 1) for r, v in zip(rows, data)]
                check("B/one-rail-signed-magnitude-limits", f"{i}-{byte}", make_reads(data, [[128]] * 5),
                      old, old_oracle, staged, 14, 14, 19, "returned")


def load_lines(run, evidence):
    bindings = evidence["rows"]
    rows = ("vcore", "fivra", "faon", "ehv")
    labels = [r["label"] for r in bindings]
    editors = [r["edit"] for r in bindings]
    cutoffs = evidence["readback"]["strict_slope_thresholds"]
    gnr_floors = evidence["readback"]["a0_gnr_word28_inclusive_floors"]
    originals = {s["input"]["name"]: s for s in evidence["examples"]}
    seed = originals["a0-encoded-value-observed-1"]
    next_sample = originals["second-edit-reads"]

    def check(edition, sample, levels, actual_prior, expected_prior, group, name, *,
              stop=None, final_cut=False, override=None):
        action = sample["action"]
        cap = fixture("c-board-loadline-" + action)
        inp = cap["inputs"]
        inp.pop("after_qt_setters", None)
        inp.update(source_build=edition + "-1506", prior_labels=actual_prior,
                   controller_gnr=sample["gnr"], b4_probe_status=64 if sample["alternate"] else 225)
        raw = list(sample["raw"])
        reads = {}
        for i, key in enumerate(rows):
            if i == 0 and sample["gnr"]:
                raw[i] = sample["word28"]
                reads[key] = {"word28": raw[i]}
            else:
                header = sample["headers"][i]
                reads[key] = {"cd_reply": [header & 255, header >> 8, raw[i] & 255, raw[i] >> 8]}
                if i == 0 and raw[i] <= evidence["readback"]["a0_non_gnr_low_raw_max"]:
                    reads[key]["word28"] = sample["word28"]
        inp["readbacks"] = reads
        if action == "apply":
            inp["edits"] = dict(zip(editors, sample["edits"]))
            if "second_edits" in sample:
                inp["second_edits"] = dict(zip(editors, sample["second_edits"]))
        if stop is not None:
            inp["after_qt_setters"] = stop
        if final_cut:
            inp["before_final_ocp_return"] = True
        run.call(group, f"{edition}-{name}", cap, edits=override)
        setters = 0 if final_cut else (19 if stop is None else stop)
        committed = [row["label"] for row in bindings if row["setter_ordinal"] <= setters]
        run.labels(labels, raw, levels, expected_prior, committed)
        run.display("staged_levels", joined(levels))
        run.raw("qt_setters", setters)
        run.display("outcome", "before-final-OCP-return" if final_cut else
                    ("returned" if stop is None else "before-next-setter"))
        if action == "apply":
            run.display("pushButton_2", "Applied!")
            for i, key in enumerate(editors):
                value = (override or {}).get(key, sample.get("second_edits", sample["edits"])[i])
                run.editor(key, value)
                if value:
                    run.raw(key, value)
                    run.display(key, int(value))
                else:
                    run.absent(key)
        else:
            run.absent("pushButton_2")
        return run.displayed(labels)

    def calculated(sample):
        levels = []
        for i, word in enumerate(sample["raw"]):
            if i == 0 and sample["gnr"]:
                level = 1 + sum(sample["word28"] < threshold for threshold in gnr_floors)
            else:
                slope = min(19.98, word * 5 / 256)
                level = 1 + sum(slope <= threshold for threshold in cutoffs)
                if i == 0 and level == 8 and sample["word28"] == 0xD013:
                    level = 7
            levels.append(level)
        return levels

    initial = old_labels(labels, "previous load line")
    old = check("linux", seed["input"], seed["observed"]["returns"], initial, initial,
                "C/independent-old-levels", "seed")
    expected_old = dict(zip(labels, seed["observed"]["displayed"]))
    for edition in EDITIONS:
        for sample in originals.values():
            inp, obs = sample["input"], sample["observed"]
            check(edition, inp, obs["returns"], old, expected_old, "C/fixed-readback-examples", inp["name"],
                  final_cut=bool(inp.get("cut_ocp")))
        for action in ("refresh", "apply"):
            sample = dict(next_sample["input"], action=action)
            for stop in [*range(19), None]:
                check(edition, sample, next_sample["observed"]["returns"], old, expected_old, "C/Qt-setter-prefix",
                      f"{action}-{stop}", stop=stop)
                if edition == "windows" and action == "refresh" and stop == 8:
                    run.sample("C/two-load-lines-published", [*labels, "qt_setters", "staged_levels"])
            check(edition, sample, next_sample["observed"]["returns"], old, expected_old, "C/final-OCP",
                  action, final_cut=True)
        overrides = {"lineEdit_12": "8", "lineEdit_13": "", "lineEdit_21": "  +1 "}
        check(edition, next_sample["input"], next_sample["observed"]["returns"], old, expected_old,
              "C/edits-independent-of-readbacks", "overrides", override=overrides)

    # Endpoints bracket the original binary64 slope predicate, independently of
    # the integer floor table used by the C++ decoder. Change only one CD reply.
    for index in range(4):
        for threshold in cutoffs:
            floor = int(threshold * 256 / 5) + 1
            for code in (floor - 1, floor, floor + 1):
                sample = deepcopy(next_sample["input"])
                sample.update(action="refresh", word28=0xD013 if code % 2 else 0xD012)
                sample["raw"][index] = code
                check(EDITIONS[code % 2], sample, calculated(sample), old, expected_old, "C/CD-level-boundaries",
                      f"{index}-{threshold}-{code}")
    for floor in gnr_floors:
        for word in (floor - 1, floor, floor + 1):
            sample = dict(originals["a0-word-boundary-51309"]["input"], word28=word)
            check(EDITIONS[word % 2], sample, calculated(sample), old, expected_old, "C/GNR-word-level-boundaries",
                  f"{word}")


def voltage_apply(run, evidence):
    rows = evidence["rows"]
    labels = [row["display"] for row in rows]
    editors = [row["edit"] for row in rows]
    originals = {s["input"]["name"]: s for s in evidence["examples"]}
    seed = originals["presence-00"]
    full = originals["independent-readbacks"]
    parsed = evidence["qt_parser_values"]

    def check(edition, sample, actual_prior, expected_prior, group, name, *, stop=None, override=None):
        cap = fixture("d-board-voltage-apply")
        inp = cap["inputs"]
        first, second = list(sample["first"]), list(sample["second"])
        inp.update(source_build=edition + "-1506", edits=dict(zip(editors, first)), prior_labels=actual_prior)
        if first != second:
            inp["second_edits"] = {key: v for key, v, orig in zip(editors, second, first) if orig != v}
        requests = len(rows)
        getter_entries = getter_returns = 14
        setters, ec_reads, notice, boundary = 19, 5, True, "returned"
        if stop:
            kind, number = stop
            if kind == "request":
                inp["at_request"] = editors[number]
                requests, notice = number + 1, False
                getter_entries = getter_returns = setters = ec_reads = 0
            elif kind == "notice":
                inp["dialog_open"] = True
                getter_entries = getter_returns = setters = ec_reads = 0
            elif kind == "getter":
                inp["before_getter_return"] = number + 1
                getter_entries, getter_returns, setters = number + 1, number, 0
            elif kind == "setter":
                inp["after_qt_setters"] = number
                setters = number
            else:
                raise ValueError("unknown fixture boundary")
            boundary = "notice" if kind == "notice" else f"{kind}-{number}"
        returned = min(len(rows), getter_returns)
        values = sample["readback"]
        inp["readback_mv"] = dict(zip(labels[:returned], values[:returned]))
        run.call(group, f"{edition}-{name}", cap, edits=override)
        run.labels(labels, values, values, expected_prior, labels[:setters])
        run.raw("outcome", boundary)
        run.raw("ec_reads", ec_reads)
        run.raw("typed_getter_entries", getter_entries)
        run.raw("typed_getter_returns", getter_returns)
        run.raw("qt_setters", setters)
        if notice:
            run.display("pushButton", "Applied!")
        else:
            run.absent("pushButton")
        for i, row in enumerate(rows):
            key, label = row["edit"], row["display"]
            caption = row["caption_pe" if edition == "windows" else "caption_elf"]
            run.caption(label, caption)
            first_value = (override or {}).get(key, first[i])
            second_value = (override or {}).get(key, second[i])
            run.editor(key, second_value)
            if i < returned:
                run.raw(label + "_readback", values[i])
                run.display(label + "_readback", values[i])
            else:
                run.absent(label + "_readback")
            if i < requests and first_value:
                number = parsed[second_value] if second_value in parsed else int(second_value)
                run.raw(key, second_value)
                run.display(key + "_parsed", number)
                run.display(key, min(row["maximum_mv"], number))
                if first_value != second_value:
                    run.display(key + "_first", first_value)
            else:
                run.absent(key)
                run.absent(key + "_parsed")
        return run.displayed(labels)

    initial = dict(zip(labels, seed["input"]["prior"]))
    old = check("linux", seed["input"], initial, initial, "D/independent-old-readbacks", "empty-apply")
    expected_old = dict(zip(labels, seed["observation"]["display"]))
    for edition in EDITIONS:
        for source in originals.values():
            sample = source["input"]
            prior = dict(zip(labels, sample["prior"]))
            cut = sample["cut"]
            stop = ("notice", 0) if cut == "notice" else ("setter", 2) if cut == "setter-2" else None
            check(edition, sample, prior, prior, "D/fixed-original-examples", sample["name"], stop=stop)
            for key, expected in zip(labels, source["observation"]["display"]):
                run.display(key, expected)
        endpoints = ([("request", i) for i in range(6)] + [("notice", 0)] +
                     [("getter", i) for i in range(14)] + [("setter", i) for i in range(7)] + [None])
        for stop in endpoints:
            check(edition, full["input"], old, expected_old, "D/request-getter-setter-prefix", str(stop), stop=stop)
            if edition == "windows" and stop == ("setter", 2):
                run.sample("D/two-voltage-labels-published", [*labels, "typed_getter_returns", "qt_setters"])
        for i, row in enumerate(rows):
            for difference in (-1, 0, 1):
                value = str(row["maximum_mv"] + difference)
                check(edition, full["input"], old, expected_old, "D/single-editor-clamp",
                      f"{row['edit']}-{value}", override={row["edit"]: value})
    for mask in range(1 << len(rows)):
        sample = deepcopy(full["input"])
        sample["first"] = [v if mask & (1 << i) else "" for i, v in enumerate(sample["first"])]
        sample["second"] = list(sample["first"])
        check(EDITIONS[mask % 2], sample, old, expected_old, "D/independent-editor-presence", f"mask-{mask:02x}")

    # Feed each actual mixed-generation display into the next operation.
    # Compute the reference history independently from the immutable source values.
    for step, (name, count) in enumerate([("independent-readbacks", 2), ("continued-after-two-published", 4),
                                          ("presence-25", 0), ("independent-readbacks", 1), ("presence-25", 6)]):
        sample = originals[name]["input"]
        old = check(EDITIONS[step % 2], sample, old, expected_old, "D/mixed-generation-feedback", str(step),
                    stop=("setter", count))
        expected_old.update(dict(zip(labels[:count], map(str, sample["readback"][:count]))))


def shared_voltage_history(run, a, d):
    labels = [row["display"] for row in d["rows"]]
    initial = old_labels(labels, "independent panel")
    actual = initial.copy()
    expected = initial.copy()
    board_sample = a["board"]["first_normal"]["observation"]
    original_words = [e["bytes"][2] + 256 * e["bytes"][3]
                      for e in a["board"]["first_normal"]["transactions"] if e["op"] == "read-block"]
    board_mv = dict(board_sample["voltage_labels"])
    app = next(x for x in d["examples"] if x["input"]["name"] == "independent-readbacks")
    app_mv = app["input"]["readback"]
    for i, (action, count) in enumerate([("apply", 6), ("board", 5), ("board", 36), ("apply", 2),
                                         ("board", 35), ("reject", 0), ("apply", 0), ("apply", 4)]):
        if action == "reject":
            cap = fixture("d-board-voltage-apply")
            cap["inputs"]["prior_labels"] = actual.copy()
            cap["inputs"]["readback_mv"].pop(labels[3])
            run.call("AD/cross-action-feedback", "incomplete-full-snapshot", cap, reject=True)
            continue
        if action == "board":
            cap = fixture("a-board-vcore1")
            cap["inputs"]["refresh_trace"] = a["board"]["first_normal"]["transactions"][:count]
            visible = labels if count == 36 else []
            words, volts = original_words, [board_mv[k] for k in labels]
        else:
            cap = fixture("d-board-voltage-apply")
            cap["inputs"]["readback_mv"] = dict(zip(labels, app_mv))
            cap["inputs"]["after_qt_setters"] = count
            visible, words, volts = labels[:count], app_mv, app_mv
        cap["inputs"]["prior_labels"] = actual.copy()
        run.call("AD/cross-action-feedback", f"{i}-{action}-{count}", cap)
        run.labels(labels, words, volts, expected, visible)
        actual = run.displayed(labels)
        expected.update({label: str(volts[j]) for j, label in enumerate(labels) if label in visible})
        if i == 6:
            run.sample("AD/reopen-after-rejection", labels)


def rejected_captures(run):
    # Change only our bounded offline JSON contract. Each read-side trace is
    # taken from a normal sample; these cases are never sent to an original.
    missing = object()
    mutations = {
        "a-board-vcore1": [
            (("original_os",), missing), (("refresh_trace",), None), (("prior_labels", "label_18"), missing),
            (("b4_probe_status",), 256), (("counterfactual_gnr_clear",), 1),
            (("refresh_trace", 3, "bytes"), [1, 2, 3]), (("refresh_trace", 3, "bytes", 2), 256),
            (("refresh_trace", 3, "bytes", 3), -1), (("refresh_trace", 3, "length"), 3)],
        "a-rail-window": [
            (("mode_reply_at_80",), 256), (("refresh_modes",), [153] * 4),
            (("refresh_modes", 2), -1), (("prior_controls",), {"lineEdit_19": ""}),
            (("prior_controls", "lineEdit_8"), 12), (("refresh_trace", 5, "bytes"), [0, 0, 0]),
            (("refresh_trace", 5, "bytes", 2), 256)],
        "b-ec-rails-refresh": [
            (("reads",), missing), (("before_vrm_return",), 0), (("before_vrm_return",), 15),
            (("after_qt_setters",), 19), (("reads", 0, "data_reg4"), 256),
            (("reads", 0, "data_reg4"), -1), (("reads", 1, "data_reg4"), None),
            (("reads", 2, "data_reg4"), missing), (("reads", 4, "status"), [128, 128]),
            (("reads", 0, "status"), []), (("reads", 0, "status"), [256]),
            (("reads", 0, "label"), "label_13"), (("prior_labels", "label_13"), None)],
        "c-board-loadline-refresh": [
            (("controller_gnr",), 1), (("b4_probe_status",), -1), (("after_qt_setters",), 19),
            (("before_final_ocp_return",), True), (("edits",), {}), (("readbacks", "ehv"), missing),
            (("readbacks", "ehv", "cd_reply"), [1, 2, 3]), (("readbacks", "faon", "cd_reply", 2), 256),
            (("readbacks", "fivra", "word28"), 51261)],
        "c-board-loadline-apply": [
            (("edits", "lineEdit_21"), missing), (("edits", "lineEdit_20"), "9"),
            (("edits", "lineEdit_13"), "0"), (("readbacks", "vcore", "word28"), 65536),
            (("second_edits",), {"lineEdit_22": "1"}), (("prior_labels", "label_44"), False)],
        "d-board-voltage-apply": [
            (("after_qt_setters",), 7), (("before_getter_return",), 0), (("before_getter_return",), 15),
            (("at_request",), "lineEdit_10"), (("dialog_open",), False), (("edits", "lineEdit_9"), missing),
            (("edits", "lineEdit_3"), 995), (("second_edits",), {"lineEdit_6": "1"}),
            (("prior_labels", "label_9"), missing), (("readback_mv", "label_18"), missing),
            (("readback_mv", "label_8"), 2147483648), (("readback_mv", "label_11"), -1),
            (("readback_mv", "label_12"), 1000.25), (("before_getter_return",), 2)]
    }
    for sample, cases in mutations.items():
        group = sample[0].upper() + "/schema-rejections"
        base = fixture(sample)
        for i, (path, value) in enumerate(cases):
            cap = deepcopy(base)
            node = cap["inputs"]
            for key in path[:-1]:
                node = node[key]
            if value is missing:
                del node[path[-1]]
            else:
                node[path[-1]] = value
            run.call(group, f"{sample}-{i}-" + joined(path, "."), cap, reject=True)
        for key, value in [("schema", 2), ("pci_vendor", 0x1022), ("gnr_sp", False)]:
            cap = deepcopy(base)
            cap[key] = value
            run.call(group, sample + "-" + key, cap, reject=True)
        cap = deepcopy(base)
        cap["inputs"]["unrecognized_capture_member"] = 1
        run.call(group, sample + "-unknown-member", cap, reject=True)
        run.call(group, sample + "-truncated", compact(base)[:-1], reject=True)
        run.call(group, sample + "-unknown-editor", base, edits={"unknown": "1"}, reject=True)
    cap = fixture("b-ec-rails-refresh")
    cap["inputs"].update(before_vrm_return=1, after_qt_setters=2)
    run.call("B/schema-rejections", "two-observation-boundaries", cap, reject=True)
    cap = fixture("d-board-voltage-partial")
    cap["inputs"]["before_getter_return"] = 14
    run.call("D/schema-rejections", "two-observation-boundaries", cap, reject=True)
    cap = fixture("a-board-prefix")
    cap["inputs"]["late_ocp_cut"] = True
    run.call("A/schema-rejections", "final-getter-before-last-voltage", cap, reject=True)
    cap = fixture("d-board-voltage-apply")
    cap["inputs"]["edits"]["lineEdit"] = ""
    cap["inputs"]["second_edits"] = {"lineEdit": "1020"}
    run.call("D/schema-rejections", "second-observation-after-blank", cap, reject=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", type=Path, required=True)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--output", type=Path)
    group.add_argument("--check", type=Path)
    args = parser.parse_args()
    originals = {k: load(REPORTS / f"r7-w890-{k}-rea.json") for k in "abcd"}
    run = Run(args.probe)
    try:
        board_voltages(run, originals["a"])
        rail_window(run, originals["a"])
        ec_rails(run, originals["b"])
        load_lines(run, originals["c"])
        voltage_apply(run, originals["d"])
        shared_voltage_history(run, originals["a"], originals["d"])
        rejected_captures(run)
        run.finish()
    finally:
        if run.process.poll() is None:
            run.process.kill()
            run.process.wait()
    totals = sum(run.groups.values(), Counter())
    totals["field_value_comparisons"] = sum(totals[k] for k in ("raw_comparisons", "display_comparisons",
                                                              "caption_comparisons"))
    totals["all_assertions"] = sum(totals[k] for k in ("field_value_comparisons", "editor_comparisons", "order_comparisons",
                                                      "result_checks", "presence_checks"))
    totals["unique_inputs_including_overrides"] = len(run.inputs)
    result = {
        "schema": "octool.r7.w890.state.v1", "platform": "W890", "baseline": "ef08469",
        "entry_points": ["decodeBoardPanelCapture", "simulateBoardPanelEdit"],
        "build_at_measurement": "Preintegration. The existing C++ board dispatcher was compiled with six W890 action "
                                "registrations in private scratch and linked with the four generated tracks and the "
                                "updated R6 rail reader. The same normal capture and edit APIs are used in both "
                                "compiler builds. Shared GUI/CLI registration and device execution are outside this receipt.",
        "reproduction": "Link analysis/tools/r6-workstation-boundary-probe.cpp and cli/json.cpp with a core containing "
                        "the six named actions, then run python analysis/tools/check-r7-w890-state.py --probe PATH "
                        "--check docs/validation/r7-w890-state.json.",
        "method": "A single persistent C++ probe processes ordered captures and editor overrides. "
                  "Every successful and rejected call receives an independent result check. Published values, "
                  "wire observations, retained explicit old fields and editor state are compared by control name. "
                  "The Python oracle uses saved ELF/PE observations, independent scalar arithmetic and explicit "
                  "publication boundaries. No original executable, hardware backend or driver is called by this verifier.",
        "actions": ["board-vcore1-refresh", "vrm-rail-refresh", "board-ec-rails-refresh",
                    "board-loadline-refresh", "board-loadline-apply", "board-voltage-apply"],
        "evidence": {
            "fresh_original_executions": 0, "fresh_original_static_windows": 0, "physical_operations": 0,
            "original_binary_sha256": originals["a"]["original_sha256"],
            "source_reports_canonical_json_sha256": {
                f"r7-w890-{k}-rea.json": hashlib.sha256(compact(report).encode("ascii")).hexdigest()
                for k, report in originals.items()},
            "A": "Both editions' matched ordered voltage samples and two fixed independent 42-setter sequences, "
                 "including Qt receiver bindings, provide values for every complete/partial publication group.",
            "B": "Five original read and setter ordinals, paired delayed/status endpoints and the recorded prior "
                 "sample define the EC oracle. Single-rail endpoint cases vary the signed-magnitude byte independently.",
            "C": "Eight original examples give returned levels and staged/publication behavior. Additional cases "
                 "bracket the recorded strict slope and GNR word comparisons. Each setter ordinal comes from its widget binding.",
            "D": "Seven original fixture examples, build-specific captions, native Qt conversion results and per-row "
                 "clamps define expectations. Each finite editor mask, getter stop and voltage setter cut uses separate readbacks."
        },
        "counts": dict(totals), "groups": dict(sorted(run.groups.items())),
        "count_scope": "Counts are per complete probe run. A field value comparison is one raw, display or caption "
                       "comparison. Editor values, absence/presence, ordered sequences and result checks are enumerated "
                       "separately. Histories feed actual prior results back into the next capture. Previously recorded "
                       "original examples and executions are excluded from fresh model counts.",
        "input_stream_sha256": run.inputs_digest.hexdigest(), "result_stream_sha256": run.outputs_digest.hexdigest(),
        "observed_examples": run.examples,
        "limits": [
            "Accepted read-side prefixes are finite capture endpoints. They make no prediction about an original "
            "program after the observation stops. Rejections exercise only the generated capture contract.",
            "The A independent window compares Qt setter arguments. The requested index is used as the explicit "
            "old string for a combo; an out-of-range physical widget selection is unmeasured.",
            "D uses typed arguments and independent readback samples. Hardware acceptance, persistence, rail units "
            "beyond the recorded display, and physical timing are unresolved. No physical writes or driver calls occurred."
        ]
    }
    if args.output:
        with args.output.open("w", encoding="utf-8", newline="\n") as stream:
            stream.write(json.dumps(result, ensure_ascii=False, indent=2, sort_keys=True) + "\n")
    if args.check and result != load(args.check):
        raise SystemExit(f"Result differs from {args.check}")
    print(compact(result["counts"]) if args.output or args.check else json.dumps(result, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()

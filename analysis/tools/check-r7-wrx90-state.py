#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the generated WRX90E state machines through the public capture/edit APIs.

Link r7-wrx90-state-probe.cpp and cli/json.cpp against the registered octool_core
with gui/core and cli on the include path, then run this file with --probe PATH.
Use --check docs/validation/r7-wrx90-state.json to compare a fresh receipt.
"""
import argparse
import hashlib
import json
import subprocess
from collections import Counter, defaultdict
from copy import deepcopy
from dataclasses import dataclass, field
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
DOCS = ROOT / "docs" / "validation"
FIXTURES = ROOT / "analysis" / "fixtures"
REFERENCE_NAMES = ["wrx90-a", "wrx90-b", "wrx90-c", "wrx90-d", "trx50-d"]


def compact(value):
    return json.dumps(value, ensure_ascii=True, sort_keys=True, separators=(",", ":"))


def digest(value):
    return hashlib.sha256(value).hexdigest()


def fixture(name):
    return json.loads((FIXTURES / f"r7-wrx90-{name}.json").read_text("utf-8"))


def truth(value):
    return "true" if value else "false"


def hexword(value, digits):
    return f"0x{value:0{digits}X}"


@dataclass
class Case:
    group: str
    name: str
    capture: dict | str
    panel: str | None
    display: dict = field(default_factory=dict)
    raw: dict = field(default_factory=dict)
    visible: dict = field(default_factory=dict)
    absent: tuple = ()
    order: tuple = ()
    edits: dict | None = None
    editors: dict | None = None
    ticks: tuple | None = None
    destruction: tuple | None = None
    display_sha256: dict = field(default_factory=dict)


def service_cases(reference):
    base = fixture("a-service-1405")
    addresses = reference["startup"]["page0_addresses"] + reference["startup"]["page1_addresses"]
    for index, obs in enumerate(reference["replay"]["startup_samples"]):
        cap = fixture("a-startup-1405")
        cap["inputs"].update(mode=obs["mode"], page0=obs["before"][0], page1=obs["before"][1])
        fields = {f"tmc_gpio_{int(addr, 16):04X}": hexword(value, 2)
                  for addr, value in zip(addresses, obs["after"][0] + obs["after"][1])}
        fields.update({f"tmc_timer_{k}": hexword(v, 4 if k == "counter" else 2) for k, v in obs["timer"].items()})
        fields.update(tmc_startup_stop=hexword(int(obs["stop"], 16), 4), tmc_slot_active=hexword(obs["active"], 4),
                      tmc_table0_writes=str(obs["table_register_writes"][0]), tmc_table1_writes=str(obs["table_register_writes"][1]))
        yield Case("A/original-startup-receipts", str(index), cap, "tr5_mb2", fields)
    for index, obs in enumerate(reference["replay"]["normal_service_samples"]):
        cap = deepcopy(base)
        cap["inputs"].update(phase=obs["phase"], active_word=obs["active_before_service"],
                             queued_word=obs["queued"], request_word=obs["mirror"], slot4_pending=obs["peer_pending"])
        order = " ".join(f"{hexword(addr, 4)}={hexword(value, 2)}" for addr, value in obs["writes"])
        yield Case("A/original-service-receipts", str(index), cap, "tr5_mb2",
                   {"tmc_slot_active": hexword(obs["active_after"], 4), "tmc_pending_mask": hexword(obs["pending_after"], 2),
                    "tmc_request_word": hexword(obs["mirror"], 4), "tmc_service_writes": order})

    low, high = 0x120, 0x1FF
    for active in [low, low + 1, 0x150, high - 1, high]:
        targets = {low, high, *(active + d for d in [-9, -8, -7, -1, 0, 1, 7, 8, 9])}
        for target in sorted(t for t in targets if low <= t <= high):
            for phase in (1, 3):
                for peer in (False, True):
                    mirror = high if peer else low
                    cap = deepcopy(base)
                    cap["inputs"].update(phase=phase, active_word=active, queued_word=target,
                                         request_word=mirror, slot4_pending=peer)
                    reached = min(max(target, active - 8), active + 8)
                    mask = (0x10 if peer else 0) | (0x20 if reached != target else 0)
                    writes = [] if reached != target else [(0xFDF3, mask)]
                    writes.extend([(0x1052, reached >> 8), (0x1053, reached & 255)])
                    yield Case("A/service-endpoints", f"{active}-{target}-{phase}-{int(peer)}", cap, "tr5_mb2", {
                        "tmc_slot_active": hexword(reached, 4), "tmc_slot_target": hexword(target, 4),
                        "tmc_slot4_active": hexword(0x148 if peer else 0x140, 4), "tmc_irq_phase": str(phase),
                        "tmc_request_word": hexword(mirror, 4), "tmc_pending_mask": hexword(mask, 2),
                        "tmc_service_flags": hexword(0x91 if mask else 0x81, 2),
                        "tmc_service_writes": " ".join(f"{hexword(a, 4)}={hexword(v, 2)}" for a, v in writes)
                    }, raw={"tmc_slot_active": hexword(active, 4), "tmc_pending_mask": hexword(0x30 if peer else 0x20, 2)})

    for first in range(256):
        cap = fixture("a-fallback-1405")
        before = [(first + 17 * i) % 256 for i in range(len(addresses))]
        cap["inputs"].update(page0=before[:8], page1=before[8:])
        after = [first | 0x20, *before[1:]]
        fields = {f"tmc_gpio_{int(addr, 16):04X}": hexword(value, 2) for addr, value in zip(addresses, after)}
        fields.update(tmc_startup_stop="0x03ED", tmc_gpio_write_order="0x0004", tmc_table0_writes="0", tmc_table1_writes="0")
        yield Case("A/fallback-bit-and-neighbours", str(first), cap, "tr5_mb2", fields)

    for key, value in [("active_word", low - 1), ("queued_word", high + 1), ("phase", 0), ("request_word", -1)]:
        cap = deepcopy(base)
        cap["inputs"][key] = value
        yield Case("A/rejections", key, cap, None)


def grid(page):
    # The recorded native grid has eight columns of row label and sixteen
    # right-aligned 10-column cells. Compare the entire UTF-8 text including LF.
    rows = [" " * 8 + "".join(f"{n:02X}".rjust(10) for n in range(16))]
    for start in range(0, 256, 16):
        rows.append(f"{start:02X}".ljust(8) + "".join(f"0x{b:02X}".rjust(10) for b in page[start:start + 16]))
    return "\n".join(rows) + "\n"


BANKS = {"initial": "0", "board-control": "2", "tmc-storage": "3"}
NEW = bytes((73 * i + 255) % 256 for i in range(256))
OLD = bytes(value ^ 255 for value in NEW)


def bank_case(group, name, os_name, selected, producer, cached, source, old, n, prior, edits=None):
    # Readiness and the selected source are independent in the Windows report.
    windows = os_name == "windows"
    data = source[:n] + old[n:] if windows else source[:n]
    cap = {"schema": 1, "board": "wrx90e", "pci_vendor": 4130, "dmi_product": "Pro WS WRX90E-SAGE SE",
           "action": "ecram-bank-view", "inputs": {"original_os": os_name, "bank": selected, "prior": prior}}
    inp = cap["inputs"]
    inp["pages"] = {producer: source[:n].hex()}
    inp["pages"].setdefault(selected, old.hex())
    requested = selected
    bank_text = BANKS[selected]
    if edits and "lineEdit_3" in edits:
        bank_text = edits["lineEdit_3"]
        requested = next(bank for bank, value in BANKS.items() if int(bank_text, 16) == int(value))
        inp["pages"].setdefault(requested, old.hex())
    if windows:
        inp["windows_sweep"] = {"bank": producer, "prefix": n, "previous_bank": cached, "previous_hex": old.hex()}
    else:
        inp["linux_cached_bank"] = cached
    complete = len(data) == 256
    seeded = prior["first_value_armed"] and bool(data)
    previous = (edits or {}).get("lineEdit_2", prior["lineEdit_2"])
    value = f"{data[0]:02X}" if seeded else previous
    display = {"lineEdit_3": bank_text, "lineEdit_2": value, "scan_bytes": str(len(data)),
               "first_value_armed": truth(prior["first_value_armed"] and not seeded),
               "textBrowser": grid(data) if complete else prior["textBrowser"], "grid_published": truth(complete),
               "vertical_scroll": str(prior["vertical"]), "horizontal_scroll": str(prior["horizontal"])}
    if windows:
        display.update(producer_bank=producer, producer_prefix=str(n), previous_bank=cached)
    else:
        display.update(selector_changed=truth(cached != requested), linux_cached_bank=requested)
    if complete:
        display.update(vertical_saved=str(prior["vertical"]), horizontal_saved=str(prior["horizontal"]), processEvents="0")
    order = ("vertical_saved", "horizontal_saved", "textBrowser", "vertical_scroll", "horizontal_scroll", "processEvents")
    return Case(group, name, cap, "rw_ecram", display,
                raw={"lineEdit_2": "QLineEdit::setText" if seeded else "Previous edit", "lineEdit_3": requested},
                absent=() if complete else ("vertical_saved", "horizontal_saved", "processEvents"),
                order=order if complete else (), edits=edits, editors={"lineEdit_2": value, "lineEdit_3": bank_text})


def bank_cases():
    for os_name in ("linux", "windows"):
        for n in range(257):
            for armed in (False, True):
                prior = {"first_value_armed": armed, "lineEdit_2": "saved", "textBrowser": "previous grid\n",
                         "vertical": 0 if armed else 2147483647, "horizontal": 2147483647 if armed else 0}
                selected = "initial" if os_name == "windows" else "tmc-storage"
                edits = {"lineEdit_3": "0X02", "lineEdit_2": "new text"} if os_name == "windows" and n % 2 else None
                yield bank_case(f"B/{os_name}-every-prefix", f"{n}-{int(armed)}", os_name, selected, "tmc-storage",
                                "board-control", NEW, OLD, n, prior, edits)

    cap = fixture("b-windows-split")
    for key, val in [("prefix", 111), ("prefix", 257), ("previous_hex", "00" * 255)]:
        invalid = deepcopy(cap)
        invalid["inputs"]["windows_sweep"][key] = val
        yield Case("B/rejections", f"{key}-{len(str(val))}-{str(val)[:3]}", invalid, None)
    invalid = deepcopy(cap)
    invalid["inputs"]["prior"]["horizontal"] = 2147483648
    yield Case("B/rejections", "scroll-outside-int", invalid, None)
    yield Case("B/rejections", "truncated-capture", compact(cap)[:-1], None)


def refresh_cases(acquire, publish):
    rows = publish["sources"]["rows"]
    labels = [row["widget"] for row in rows]
    placeholders = {row["widget"]: row["setup_text"] for row in rows}
    mask = int(publish["sources"]["checkbox"]["mask"], 16)
    boundaries = [f"label/{label}" for label in labels] + ["checkbox/read", "checkbox/set", "controller/drop/1", "controller/drop/0", None]
    for series in acquire["series"]:
        if not series["name"].startswith("open-and-refresh-"):
            continue
        opening, sparse = series["calls"][0], series["calls"][-2]
        for later in (False, True):
            base = fixture("c-opening")
            inp = base["inputs"]
            inp.update(responds_at_d2=series["d2_present"], responds_at_6c=series["probe_6c_present"])
            opening_step = dict(acquire["captures"]["opening"], edits={})
            inp["refreshes"] = [opening_step]
            if later:
                inp["refreshes"].append(dict(acquire["captures"][sparse["input_capture"]], edits=sparse["edits"]))
            previous = opening["cache_at_shared_publication"] if later else placeholders
            call = sparse if later else opening
            current = call["cache_at_shared_publication"]
            for n, stop in enumerate(boundaries):
                for enable in (0, 255):
                    cap = deepcopy(base)
                    final = cap["inputs"]["refreshes"][-1]
                    final["enable"] = enable
                    if stop:
                        final["stop_before"] = stop
                    display = {label: str(current[label] if i < n else previous[label]) for i, label in enumerate(labels)}
                    checkbox = ("false" if later else "Unobserved") if n < 16 else truth(bool(enable & mask))
                    display.update(checkBox=checkbox, published_labels=str(min(n, 14)), enable_read_returned=truth(n >= 15),
                                   checkbox_setter_returned=truth(n >= 16), first_refresh=truth(not later and n < 16),
                                   sampled_edits=" ".join(call["sampled_edits"]), completed_refreshes=str(int(later) + int(stop is None)))
                    raw = {label: str(value) for label, value in current.items()}
                    raw.update(checkBox=str(enable) if n >= 15 else "No current read return", first_refresh=truth(not later))
                    yield Case("C/open-and-later-publication", f"{series['name']}-{int(later)}-{n}-{enable}", cap,
                               "tr5_mb2", display, raw=raw, visible={"d1_6": series["d2_present"]}, order=tuple(labels))

    cap = fixture("c-opening")
    step = cap["inputs"]["refreshes"][0]
    for count in [0, 1, 2, 31, 32, 33]:
        test = deepcopy(cap)
        test["inputs"]["refreshes"] = [step] * count
        if count not in (0, 33):
            yield Case("C/history-length", str(count), test, "tr5_mb2",
                       {"completed_refreshes": str(count), "label_35": "2400", "checkBox": "false"},
                       raw={"first_refresh": truth(count == 1)})
        else:
            yield Case("C/rejections", str(count), test, None)

    for endpoint in ("hidden-clock", "nonfinal-cut", "edition"):
        test = fixture("c-sparse")
        edits = None
        if endpoint == "hidden-clock":
            test["inputs"]["responds_at_d2"] = False
            edits = {"d1_6": "100"}
        elif endpoint == "nonfinal-cut":
            test["inputs"]["refreshes"][0]["stop_before"] = "checkbox/set"
        else:
            test["inputs"]["original_os"] = "linux"
        yield Case("C/rejections", endpoint, test, None, edits=edits)

    # Same preceding two complete refreshes as the captured partial MC read.
    series = next(s for s in acquire["series"] if s["name"] == "internal-clock-and-later-partial-mc")
    before, final = series["calls"][-2:]
    cap = fixture("c-mc-pending")
    # A returned high byte has already cleared the previous low byte at the next read.
    word = cap["inputs"]["refreshes"][-1]["selectors"][4][0]
    pending = final["pause_before_return"]
    for stop, current in [("lineEdit_7/ec/8", word & 0xff00),
                          (pending["before_callback"], pending["cache"]["label_14"]),
                          (None, final["cache_at_shared_publication"]["label_14"])]:
        test = deepcopy(cap)
        if stop:
            test["inputs"]["refreshes"][-1]["stop_before"] = stop
        else:
            del test["inputs"]["refreshes"][-1]["stop_before"]
        display = before["cache_at_shared_publication"]["label_14"] if stop else current
        yield Case("C/retained-mc-value", stop or "returned", test, "tr5_mb2",
                   {"label_14": str(display), "published_labels": "0" if stop else "14", "d1_5": "101"},
                   raw={"label_14": str(current)}, visible={"d1_6": False})


def lifecycle_cases(reference):
    base = fixture("d-linux-opening")
    for edition, binary in [("linux", "elf"), ("windows", "pe")]:
        native = reference["results"][binary]
        period = next(event[2] for event in native["scenarios"][0]["events"] if event[1] == "startTimer")
        title = native["opening_form"]["title"]
        windows = edition == "windows"

        def capture(events, view=1):
            cap = deepcopy(base)
            cap["inputs"].update(original_os=edition, events=events, view_window=view)
            return cap

        def advance(t):
            return {"op": "advance", "to_ms": t}

        opened = {"op": "open"}
        close = {"op": "close", "window": 1}
        delete = {"op": "delete", "window": 1}
        text = {"lineEdit_3": "2", "lineEdit": "10", "lineEdit_2": "9A"}
        edit = {"op": "edit", "window": 1, "fields": text}
        fresh = {"lineEdit_3": "0", "lineEdit": "", "lineEdit_2": ""}

        for closing_time in (0, 1, period - 1, period, period + 1, 2 * period - 1, 2 * period,
                             2 * period + 1, 59999, 60000):
            before = [opened, edit, {"op": "other-timer", "window": 1}, advance(closing_time)]
            deadlines = tuple((1, t) for t in range(period, closing_time + 1, period))
            for phase, tail in [("shown", []), ("delete-pending", [close]), ("destroyed", [close, delete, advance(60000)])]:
                gone = phase == "destroyed"
                shown = phase == "shown"
                display = dict(text, window_state=phase, window_count="1", timer_active=truth(not gone),
                               timer_callbacks=str(len(deadlines)), last_timeout_ms=str(deadlines[-1][1]) if deadlines else "",
                               clock_ms=str(60000 if gone else closing_time), windowTitle=title)
                if windows:
                    display.update(reader_state="finished-after-sweep" if gone else "at-sweep",
                                   reader_run=truth(not gone), reader_complete=truth(gone))
                else:
                    display.update(reader_state="absent")
                yield Case("D/tick-close-delete", f"{edition}-{closing_time}-{phase}", capture(before + tail), "rw_ecram",
                           display, visible={name: shown for name in [*text, "textBrowser", "windowTitle"]},
                           absent=() if windows else ("reader_run", "reader_complete"), editors=text if shown else {},
                           ticks=deadlines, destruction=(1,) if gone else ())

        # Staggering two opens avoids dependence on the scheduler's same-timestamp order.
        # Both first deadlines return at exactly 2000 ms after each individual open.
        overlap = [opened, edit, advance(750), opened, advance(2750), close, delete, advance(6750)]
        deadlines = ((1, 2000), (2, 2750), (2, 4750), (2, 6750))
        for view in (1, 2):
            shown = view == 2
            selected = fresh if shown else text
            display = dict(selected, window_number=str(view), window_count="2", timer_callbacks="3" if shown else "1",
                           last_timeout_ms="6750" if shown else "2000", timer_active=truth(shown),
                           window_state="shown" if shown else "destroyed", reader_state="finished-after-sweep" if windows else "absent")
            if windows:
                display.update(reader_run="false", reader_complete="true")
            yield Case("D/overlap-keeps-survivor-timer", f"{edition}-{view}", capture(overlap, view), "rw_ecram",
                       display, visible={"windowTitle": shown}, editors=selected if shown else {}, ticks=deadlines, destruction=(1,))

        # Reopen after the first window's completed teardown. Edits and timers
        # are per-window; Windows has one process-wide reader run flag.
        for gap in (0, 1, period - 1, period, period + 1):
            reopen = [opened, edit, advance(100), close, delete, advance(100 + gap), opened]
            for elapsed in (0, period - 1, period, period + 1, 2 * period):
                events = reopen + [advance(100 + gap + elapsed)]
                ticks = tuple((2, 100 + gap + t) for t in range(period, elapsed + 1, period))
                display = dict(fresh, window_count="2", window_state="shown", windowTitle=title,
                               timer_callbacks=str(len(ticks)), last_timeout_ms=str(ticks[-1][1]) if ticks else "",
                               reader_state="returned-without-sweep" if windows else "absent")
                if windows:
                    display.update(reader_run="false", reader_complete="true")
                yield Case("D/reopened-viewer", f"{edition}-{gap}-{elapsed}", capture(events, 2), "rw_ecram",
                           display, visible={"textBrowser": True}, editors=fresh, ticks=ticks, destruction=(1,))

        last = {"op": "other-timer", "window": 1}
        for name, original_fixture in [("close-reopen", "d-windows-reopen"), ("two-windows", "d-windows-overlap")]:
            obs = next(s for s in native["scenarios"] if s["name"] == name)
            events = fixture(original_fixture)["inputs"]["events"]
            events.extend([{"op": "close", "window": 2}, {"op": "delete", "window": 2}, advance(obs["final_simulated_ms"])])
            ticks = tuple((r[0], r[2]) for r in obs["events"] if r[1] == "refreshBoundary")
            destruction = tuple(r[0] for r in obs["events"] if r[1] == "destroyWidget")
            yield Case("D/original-lifecycle-receipts", f"{edition}-{name}", capture(events, 2), "rw_ecram",
                       {"timer_callbacks": str(obs["ticks"][1]), "window_state": "destroyed", "timer_active": "false"},
                       ticks=ticks, destruction=destruction, editors={})
        for name, events, view, count in [
                ("last-window", [opened] * 16, 16, 16), ("last-event", [opened] + [last] * 127, 1, 1)]:
            yield Case("D/capture-capacity", f"{edition}-{name}", capture(events, view), "rw_ecram",
                       {"window_count": str(count), "window_number": str(view), "timer_callbacks": "0"},
                       editors=fresh, ticks=(), destruction=())
        # Native disconnect is in the destructor; these artificial delays test
        # only the explicit scheduling contract of the generated model.
        for t in (1, period - 1, period, period + 1):
            ticks = tuple((1, tick) for tick in range(period, t + 1, period))
            events = [opened, close, advance(t), delete, advance(60000)]
            yield Case("D/explicit-deferred-delete-schedule", f"{edition}-{t}", capture(events), "rw_ecram",
                       {"window_state": "destroyed", "timer_active": "false", "timer_callbacks": str(len(ticks))},
                       editors={}, ticks=ticks, destruction=(1,))
        for name, events, view, override in [
                ("empty-events", [], 1, None), ("zero-view", [opened], 0, None),
                ("too-many-windows", [opened] * 17, 16, None), ("too-many-events", [opened] + [last] * 128, 1, None),
                ("clock-past-end", [opened, advance(60001)], 1, None),
                ("clock-regression", [opened, advance(1), advance(0)], 1, None),
                ("edit-pending", [opened, close], 1, text), ("edit-after-delete", [opened, close, delete], 1, text),
                ("unopened-second", [opened], 2, None)]:
            yield Case("D/rejections", f"{edition}-{name}", capture(events, view), None, edits=override)


class Run:
    def __init__(self, probe):
        self.probe = probe
        self.groups = defaultdict(Counter)
        self.input_hash = hashlib.sha256()
        self.output_hash = hashlib.sha256()
        self.inputs = set()

    def execute(self, cases):
        packets = []
        for case in cases:
            capture = case.capture if isinstance(case.capture, str) else compact(case.capture)
            packets.append(capture + "\n" + compact(case.edits) + "\n")
        process = subprocess.run([self.probe], input="".join(packets).encode(), stdout=subprocess.PIPE, check=True)
        lines = process.stdout.splitlines()
        if len(lines) != len(cases):
            raise ValueError(f"Probe returned {len(lines)} lines for {len(cases)} requests")
        outputs = []
        for case, packet, line in zip(cases, packets, lines):
            result = json.loads(line)
            stats = self.groups[case.group]
            stats["public_cases"] += 1
            fingerprint = digest(packet.encode())
            self.inputs.add(fingerprint)
            self.input_hash.update((fingerprint + "\n").encode())

            def compare(key, found, expected):
                if found != expected:
                    raise ValueError(f"{case.group} {case.name}, {key}: expected {str(expected)[:160]!r}, "
                                     f"got {str(found)[:160]!r}; {result['detail'][:160]}")
                stats["comparisons"] += 1
                self.output_hash.update((compact([case.group, case.name, key, found]) + "\n").encode())

            compare("accepted", result["error"] == 0, case.panel is not None)
            if case.panel is None:
                stats["rejected"] += 1
                compare("error-detail", bool(result["detail"]), True)
                compare("fields", result["fields"], [])
                compare("editors", result["editors"], {})
                outputs.append({})
                continue
            stats["accepted"] += 1
            compare("panel", result["panel"], case.panel)
            fields = {row[0]: row[1:] for row in result["fields"]}
            compare("unique-field-identities", len(fields), len(result["fields"]))
            for section, expected, index in [("display", case.display, 1), ("raw", case.raw, 0), ("visible", case.visible, 2)]:
                for key, value in expected.items():
                    if key not in fields:
                        raise ValueError(f"Missing {key} in {case.group} {case.name}")
                    compare(f"{key}.{section}", fields[key][index], value)
            for name in case.absent:
                compare(f"{name}.absent", name not in fields, True)
            for name, expected in case.display_sha256.items():
                compare(f"{name}.display-sha256", digest(fields[name][1].encode()), expected)
            if case.order:
                compare("field-order", tuple(key for key in fields if key in case.order), case.order)
            if case.editors is not None:
                compare("editors", result["editors"], case.editors)
            if case.ticks is not None:
                trace = [event.split() for event in fields["lifecycle_trace"][1].splitlines()]
                actual = tuple((int(row[0]), int(row[2])) for row in trace if row[1] == "refreshBoundary")
                compare("all-window-deadlines", actual, case.ticks)
                teardown = ["disconnect", "killTimer", "destroyTimer", "releaseUi", "destroyWidget"]
                actual = [(int(row[0]), row[1]) for row in trace if row[1] in teardown]
                compare("teardown-order", actual, [(view, op) for view in case.destruction for op in teardown])
            outputs.append({key: row[1] for key, row in fields.items()})
        return outputs


def check_recorded_grids(run, reference):
    pages = fixture("b-linux-full")["inputs"]["pages"]
    for edition in ("linux", "windows"):
        cached = "initial"
        grid_text, prior_value, armed = "previous complete grid", "old value", True
        for index, obs in enumerate(reference["scenarios"][edition]):
            bank = obs["selected"]
            cap = fixture("b-linux-full")
            inp = cap["inputs"]
            if edition == "linux":
                if index == 3:
                    prior_value = "7E"  # The fixed replay edits the Value box between refreshes.
                inp.update(linux_cached_bank=cached, pages={bank: pages[bank][:2 * obs["cells"]]})
            else:
                if index == 1:
                    prior_value = "6A"
                del inp["linux_cached_bank"]
                previous = obs["previous"]
                inp.update(pages={bank: pages[bank][:2 * obs["producer_bytes"]]},
                           windows_sweep={"bank": bank, "prefix": obs["producer_bytes"],
                                          "previous_bank": previous, "previous_hex": pages[previous]})
            vertical, horizontal = obs["scroll_after"]
            inp.update(original_os=edition, bank=bank, prior={"lineEdit_2": prior_value, "first_value_armed": armed,
                                                              "textBrowser": grid_text, "vertical": vertical, "horizontal": horizontal})
            expected = {"lineEdit_2": obs["first_value_after"], "first_value_armed": truth(obs["first_value_armed"]),
                        "grid_published": truth(obs["grid_published"]), "scan_bytes": str(obs["cells"]),
                        "vertical_scroll": str(vertical), "horizontal_scroll": str(horizontal)}
            case = Case("B/original-grid-receipts", f"{edition}-{index}", cap, "rw_ecram", expected,
                        display_sha256={"textBrowser": obs["grid_sha256"]})
            result, = run.execute([case])
            grid_text, prior_value = result["textBrowser"], result["lineEdit_2"]
            armed = result["first_value_armed"] == "true"
            cached = bank


def check_bank_history(run):
    # Feed actual returned widget state back as input. The expected state evolves
    # independently, from the intended complete image and the one-shot seed rule.
    oracle = {"first_value_armed": True, "lineEdit_2": "unseeded", "textBrowser": "last complete grid",
              "vertical": 213, "horizontal": 0}
    observed = dict(oracle)
    cached = "initial"
    for step, (selected, source, count) in enumerate([
            ("initial", OLD, 0), ("initial", OLD, 1), ("initial", OLD, 255), ("initial", OLD, 256),
            ("tmc-storage", NEW, 1), ("tmc-storage", NEW, 256), ("initial", OLD, 0), ("initial", OLD, 256)]):
        edits = {"lineEdit_2": "retained through bank change"} if step == 4 else None
        case = bank_case("B/feedback-from-previous-result", str(step), "linux", selected, selected, cached,
                         source, OLD, count, oracle, edits)
        case.capture["inputs"]["prior"] = observed
        result, = run.execute([case])
        observed = {"first_value_armed": result["first_value_armed"] == "true", "lineEdit_2": result["lineEdit_2"],
                    "textBrowser": result["textBrowser"], "vertical": int(result["vertical_scroll"]),
                    "horizontal": int(result["horizontal_scroll"])}
        oracle = dict(oracle, first_value_armed=(step == 0), textBrowser=grid(source) if count == 256 else oracle["textBrowser"],
                      lineEdit_2="unseeded" if step == 0 else (f"{OLD[0]:02X}" if step < 4 else "retained through bank change"))
        cached = selected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    refs = {}
    ref_hashes = {}
    for name in REFERENCE_NAMES:
        path = DOCS / f"r7-{name}-rea.json"
        payload = path.read_bytes()
        refs[name] = json.loads(payload)
        # Source-control autocrlf may change byte representation across hosts.
        ref_hashes[path.name] = digest(compact(refs[name]).encode())
    run = Run(args.probe.resolve())
    run.execute(list(service_cases(refs["wrx90-a"])))
    check_recorded_grids(run, refs["wrx90-b"])
    run.execute(list(bank_cases()))
    check_bank_history(run)
    run.execute(list(refresh_cases(refs["wrx90-c"], refs["trx50-d"])))
    run.execute(list(lifecycle_cases(refs["wrx90-d"])))
    totals = sum(run.groups.values(), Counter())
    report = {"schema": 1, "platform": "WRX90E", "round": "R7", "role": "bounded state and publication verification",
              "entry_points": ["decodeBoardPanelCapture", "simulateBoardPanelEdit"],
              "method": "One C++ public result per request. The original-receipts groups compare saved startup, service, grid or lifecycle "
                        "observations directly. C combines previously observed member values with independently recorded widget order and "
                        "setup text. Other groups use finite state properties, public input limits and deterministic fixture scheduling.",
              "evidence": {"fresh_original_executions": 0, "fresh_static_scans": 0, "physical_operations": 0,
                           "source_report_canonical_json_sha256": ref_hashes},
              "totals": dict(totals, distinct_public_inputs=len(run.inputs)), "groups": dict(sorted(run.groups.items())),
              "input_sequence_sha256": run.input_hash.hexdigest(), "compared_output_sequence_sha256": run.output_hash.hexdigest(),
              "limits": ["Each public request runs only the supplied finite capture. C has Windows acquisition evidence. "
                         "B and D have separate Windows and Linux capture expectations.",
                         "Time advances under a deterministic clock. Reader scheduling, physical sensor values, GPIO function, "
                         "timer frequency and electrical behavior remain unresolved.",
                         "The B grid and D lifecycle are separate actions. The lifecycle stops at a refresh callback. "
                         "The bounded service observes one IRQ at a time."]}
    output = json.dumps(report, ensure_ascii=False, sort_keys=True, indent=2) + "\n"
    if args.output:
        args.output.write_bytes(output.encode("utf-8"))
    if args.check and json.loads(args.check.read_text("utf-8")) != report:
        raise SystemExit(f"Receipt differs from {args.check}")
    print(compact(report["totals"]) if args.output or args.check else output, end="\n" if args.output or args.check else "")


if __name__ == "__main__":
    main()

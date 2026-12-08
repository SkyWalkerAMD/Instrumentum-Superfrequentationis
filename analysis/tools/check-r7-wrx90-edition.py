#!/usr/bin/env python3
"""Compare six WRX90E board actions with normal ELF, PE and 1405 instruction runs.

Pass --probe a build of analysis/tools/r6-workstation-boundary-probe.cpp linked
with cli/json.cpp and octool_core. It calls the public decoder and edit API.
All denied, short and timed-out captures in this suite go only to that probe.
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

from unicorn import UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64, Uc, x86_const as x86


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
A, B, D = [runpy.run_path(str(HERE / f"replay-r7-wrx90-{letter}.py")) for letter in "abd"]
TR5 = runpy.run_path(str(HERE / "replay-r7-trx50-d.py"))
FIRMWARE = "MBEC-X690-0139"
BOARD = "Pro WS WRX90E-SAGE SE"
PANELS = {"A": "tr5_mb2", "B": "rw_ecram", "C": "tr5_mb2", "D": "rw_ecram"}
ORIGINAL = "healthy-original"
MODEL = "bounded-model-only"


def encode(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=True)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def check(condition, message):
    if not condition:
        raise ValueError(message)


def truth(value):
    return "true" if value else "false"


def hex_value(value, width):
    return f"0x{value:0{width}X}"


def envelope(action, inputs):
    return dict(schema=1, board="wrx90e", pci_vendor=0x1022, dmi_product=BOARD, action=action, inputs=inputs)


class Suite:
    def __init__(self):
        self.cases = []
        self.source = Counter()
        self.pairs = []
        self.examples = {}
        self.healthy = {}
        self.static_anchors = {}

    def add(self, name, track, group, basis, capture, display=None, *, raw=None, visible=None,
            edits=None, order=(), override=None, reject=False, lifecycle=None):
        line = capture if isinstance(capture, str) else encode(capture)
        if override is not None:
            line += "\t" + encode(override)
        self.cases.append((name, track, group, basis, line, display or {}, raw or {}, visible or {},
                           edits or {}, tuple(order), reject, lifecycle))
        if basis == ORIGINAL:
            self.healthy.setdefault(capture["action"], (deepcopy(capture), dict(display), track))

    def pair(self, left, right, fields, equal):
        self.pairs.append((left, right, fields, equal))

    def compare(self, probe):
        data = "\n".join(row[4] for row in self.cases) + "\n"
        run = subprocess.run([str(probe.resolve())], input=data, capture_output=True, encoding="utf-8",
                             check=True, timeout=180)
        lines = run.stdout.splitlines()
        check(len(lines) == len(self.cases), "probe output row count")
        grouped, counts, outputs, case_names = defaultdict(list), Counter(), {}, set()
        needed = {name for a, b, _, _ in self.pairs for name in (a, b)}
        for case, line in zip(self.cases, lines):
            name, track, group, basis, _, display, raw, visible, edits, order, rejected, lifecycle = case
            check(name not in case_names, "duplicate case " + name)
            case_names.add(name)
            result = json.loads(line)
            rows = result["fields"]
            obs = []

            def compare(label, actual, expected):
                check(actual == expected, f"{name}/{label}: {str(actual)[:160]!r} != {str(expected)[:160]!r}")
                obs.append((label, actual))

            if rejected:
                compare("refused", result["error"] != 0, True)
                compare("discarded fields", rows, [])
                compare("discarded edits", result["edits"], {})
            else:
                compare("error", result["error"], 0)
                compare("panel", result["panel"], PANELS[track])
                fields = {f[0]: f for f in rows}
                compare("unique control IDs", len(fields), len(rows))
                for index, expected in ((2, display), (1, raw), (3, visible)):
                    for key, value in expected.items():
                        compare(f"{key}/{('id', 'raw', 'display', 'visible')[index]}", fields[key][index], value)
                for key, value in edits.items():
                    compare(key + "/edit", result["edits"][key], value)
                if order:
                    compare("publication order", [f[0] for f in rows if f[0] in order], list(order))
                if lifecycle is not None:
                    events = [line.split() for line in fields["lifecycle_trace"][2].splitlines()]
                    compare("ordered timer and reader events", [r for r in events if r[1] in LIFECYCLE_EVENTS], lifecycle)
                if name in needed:
                    outputs[name] = {key: f[2] for key, f in fields.items()}
            grouped[(track, group, basis)].append([name, len(obs), digest(encode(obs).encode())])
            counts["original_compared_model_runs" if basis == ORIGINAL else "model_only_runs"] += 1
            counts["model_assertions"] += len(obs)
            counts["accepted" if not rejected else "refused"] += 1
        pairs = []
        for left, right, fields, equal in self.pairs:
            a = [outputs[left][key] for key in fields]
            b = [outputs[right][key] for key in fields]
            check((a == b) == equal, f"{left}/{right}: edition comparison for {fields}")
            pairs.append(dict(left=left, right=right, fields=fields, equal=equal))
        counts["additional_cross_edition_assertions"] = len(pairs)
        counts["model_runs"] = len(self.cases)
        groups = [dict(track=t, group=g, evidence=b, model_runs=len(rows),
                       assertions=sum(r[1] for r in rows), case_projection_sha256=digest(encode(rows).encode()))
                  for (t, g, b), rows in sorted(grouped.items())]
        return dict(counts=dict(sorted(counts.items())), groups=groups, between_editions=pairs)


PACKING = {
    "linux": (0, 0x9ceb5c, 0x9ceb7f, 0x9ceb94, 0x15cd120, 0x4b2950, "XMM0", "EDX", "ESI", "ECX"),
    "windows": (B["PE"], 0xce6241, 0xce625e, 0xce626f, 0xf912b0, 0x4d75e0, "XMM6", "R8", "RDX", "R9"),
}


def host_pair(image, edition, edit):
    """Run just the two in-range scalar/packing fragments, ending before each writer."""
    base, start, first, second, literal, writer, xmm, bank, register, payload = PACKING[edition]
    machine = Uc(UC_ARCH_X86, UC_MODE_64)
    for rva, length in ((start, second + 5 - start), (literal, 8)):
        address = base + rva
        machine.mem_map(address & ~0xfff, 0x1000)
        machine.mem_write(address, image.read(address, length))
    def reg(name):
        return getattr(x86, "UC_X86_REG_" + name)

    steps = 0

    def count(*_):
        nonlocal steps
        steps += 1

    machine.hook_add(UC_HOOK_CODE, count)
    machine.reg_write(reg(xmm), int.from_bytes(struct.pack("<d", edit), "little"))
    pair = []
    for begin, end in ((start, first), (first + 5, second)):
        call = image.read(base + end, 5)
        check(call[0] == 0xe8 and end + 5 + struct.unpack("<i", call[1:])[0] == writer, "host call target")
        machine.emu_start(base + begin, base + end, count=24)
        check(machine.reg_read(reg("RIP")) == base + end, "host ABI endpoint")
        args = [machine.reg_read(reg(r)) & 255 for r in (bank, register, payload)]
        check(args[:2] == [3, 0x6e + len(pair)], "named request byte")
        pair.append(args[2])
    return pair, steps


def apply_observation(image, pair, phase):
    cpu = A["Replay"](image)
    cpu.put(0x1052, 0x171)
    cpu.run(0x2030, 0x9a42)
    boot = cpu.word(0x1052)
    cpu.transaction(0xff, 3)
    cpu.transaction(0x6e, pair[0])
    cpu.transaction(0x6f, pair[1])
    readback = cpu.transaction(0x6e) * 256 + cpu.transaction(0x6f)
    cpu.xram[0xfe84] = phase
    cpu.run(0x800b)
    cpu.run(0xb0b8, 0xdf3f)
    values = dict(tmc_boot_active=boot, tmc_readback=readback, tmc_slot_active=cpu.word(0x1052),
                  tmc_slot_target=cpu.word(0xfded), tmc_request_word=cpu.word(0xf76e))
    display = {key: hex_value(value, 4) for key, value in values.items()}
    for key, value in (("tmc_host_high", pair[0]), ("tmc_host_low", pair[1]),
                       ("tmc_pending_mask", cpu.xram[0xfdf3]), ("tmc_service_flags", cpu.xram[0xf4d0])):
        display[key] = hex_value(value, 2)
    return display, cpu.instructions


def track_a(suite, fw, images):
    cases = ((1800, 1), (2049, 3), (2050, 1), (2099, 3), (2100, 1), (2106, 3), (2107, 1),
             (2149, 3), (2150, 1), (2157, 3), (2400, 1), (3199, 3))
    for edit, phase in cases:
        pairs = {}
        for os in PACKING:
            pairs[os], instructions = host_pair(images[os], os, edit)
            suite.source["A_" + os + "_host_packing_instructions"] += instructions
        check(pairs["linux"] == pairs["windows"], "paired host packing")
        expected, steps = apply_observation(fw, pairs["linux"], phase)
        suite.source["A_1405_apply_sessions"] += 1
        suite.source["A_1405_instruction_executions"] += steps
        for os in PACKING:
            cap = envelope("tmc-slot5-apply-1405", dict(original_os=os, firmware=FIRMWARE,
                                                       phase=phase, lineEdit_17=str(edit)))
            suite.add(f"A/{os}/{edit}", "A", "host pair, independent EC readback and delivered timer", ORIGINAL,
                      cap, {**expected, "lineEdit_17": str(edit)}, edits={"lineEdit_17": str(edit)})
            if edit in (2099, 2150):
                edited = deepcopy(cap)
                edited["inputs"]["lineEdit_17"] = "2100"
                suite.add(f"A/editor/{os}/{edit}", "A", "public TMC edit of an existing capture", ORIGINAL,
                          edited, expected, edits={"lineEdit_17": str(edit)}, override={"lineEdit_17": str(edit)})
            suite.source["A_" + os + "_host_packings"] += 1
        if edit in (2099, 2100, 2107, 2150):
            suite.pair(f"A/linux/{edit}", f"A/windows/{edit}", list(expected), True)
        if edit == 2150:
            suite.examples["A_2150_one_service"] = expected
    for mode in (0, 1, 2, 128, 129, 255):
        before = [(mode * 17 + 59 + i * 31) & 255 for i in range(13)]
        row = A["startup_case"](fw, mode, before[:8], before[8:])
        timer = dict(tcon=0xa0, tmod=0xce, ie=0xc4, sfr86=0x50, counter=0x4567)
        cap = envelope("tmc-startup-1405", dict(firmware=FIRMWARE, route="checked-entry", mode=mode,
                       page0=before[:8], page1=before[8:], active_word=0x171, timer_before=timer))
        after = dict(tmc_slot_active=hex_value(row["active"], 4), tmc_startup_stop=hex_value(int(row["stop"], 16), 4),
                     tmc_table0_writes=str(row["table_register_writes"][0]),
                     tmc_table1_writes=str(row["table_register_writes"][1]))
        for addr, byte in zip(A["PORT0"] + A["PORT1"], row["after"][0] + row["after"][1]):
            after[f"tmc_gpio_{addr:04X}"] = hex_value(byte, 2)
        for key, value in row["timer"].items():
            after["tmc_timer_" + key] = hex_value(value, 4 if key == "counter" else 2)
        suite.add(f"A/startup/{mode}", "A", "two startup tables and timer registers", ORIGINAL, cap, after)
        suite.source["A_1405_startup_sessions"] += 1
        suite.source["A_1405_instruction_executions"] += row["instructions"]
    for prior in (0, 0x55, 0xaa, 0xff):
        row = A["selector_case"](fw, prior, True)
        cap = envelope("tmc-startup-1405", dict(firmware=FIRMWARE, route="boot-fallback",
                                               page0=[prior] * 8, page1=[prior] * 5))
        after = {f"tmc_gpio_{addr:04X}": hex_value(row["written_value"] if addr == int(row["written_address"], 16)
                                                  else prior, 2) for addr in A["PORT0"] + A["PORT1"]}
        suite.add(f"A/fallback/{prior}", "A", "boot fallback selector byte and neighboring registers", ORIGINAL,
                  cap, after)
        suite.source["A_1405_fallback_sessions"] += 1
        suite.source["A_1405_instruction_executions"] += row["instructions"]
    for peer in (False, True):
        for active, target in ((0x150, 0x148), (0x150, 0x149), (0x150, 0x150), (0x148, 0x150), (0x148, 0x151)):
            phase = 3 if peer else 1
            row = A["service_case"](fw, phase, active, target, peer)
            cap = envelope("tmc-slot5-service-1405", dict(firmware=FIRMWARE, phase=phase, active_word=active,
                                                         queued_word=target, request_word=0x144, slot4_pending=peer))
            order = " ".join(f"0x{address:04X}=0x{value:02X}" for address, value in row["writes"])
            expected = dict(tmc_slot_active=hex_value(row["active_after"], 4), tmc_slot_target=hex_value(row["queued"], 4),
                            tmc_request_word=hex_value(row["mirror"], 4), tmc_pending_mask=hex_value(row["pending_after"], 2),
                            tmc_service_writes=order)
            suite.add(f"A/service/{phase}/{active}/{target}", "A", "settled and pending service order",
                      ORIGINAL, cap, expected)
            suite.source["A_1405_service_sessions"] += 1
            suite.source["A_1405_instruction_executions"] += row["instructions"]


def bank_page(os, selected, pages, prior, *, cached=0, produced=0, prefix=256, previous=None):
    names = B["NAMES"]
    inputs = dict(original_os=os, bank=names[selected], pages={names[k]: v.hex() for k, v in pages.items()}, prior=prior)
    if os == "linux":
        inputs["linux_cached_bank"] = names[cached]
    else:
        sweep = dict(bank=names[produced], prefix=prefix)
        if previous is not None:
            sweep.update(previous_bank=names[previous], previous_hex=B["fixed_page"](previous).hex())
        inputs["windows_sweep"] = sweep
    return envelope("ecram-bank-view", inputs)


def track_b(suite, images, elf_path):
    pages = {k: B["fixed_page"](k) for k in B["NAMES"]}
    digits = {"linux": [s[2:] for s in B["R3"]["native_hex_cells"](elf_path)],
              "windows": B["native_windows_digits"](images["windows"])}
    row_labels = {os: B["native_row_labels"](images[os], base) for os, base in (("linux", 0), ("windows", B["PE"]))}
    viewers = {os: B[cls](images[os], digits[os], row_labels[os])
               for os, cls in (("linux", "LinuxViewer"), ("windows", "WindowsViewer"))}
    suite.source["B_digit_formatter_invocations"] = sum(map(len, digits.values()))
    suite.source["B_row_formatter_invocations"] = sum(map(len, row_labels.values()))
    producer = B["WindowsProducer"](images["windows"])
    order = ("vertical_saved", "horizontal_saved", "textBrowser", "vertical_scroll", "horizontal_scroll", "processEvents")
    old_bank, old_producer = 0, 0
    grids = {}
    for index, (wanted, producing) in enumerate(((0, 0), (2, 0), (2, 2), (3, 3))):
        for os, viewer in viewers.items():
            v, h = 13 + index * 3, 2 + index * 5
            prior = dict(lineEdit_2=viewer.edit, first_value_armed=bool(viewer.word(B["PANEL"] + 0x30, 1)),
                         textBrowser=viewer.browser, vertical=v, horizontal=h)
            cap = bank_page(os, wanted, pages, prior, cached=old_bank, produced=producing)
            if os == "linux":
                viewer.refresh(wanted, pages[wanted], 256, v, h)
            else:
                front = producer.capture(old_producer, producing, 256)
                suite.source["B_windows_complete_worker_sweeps"] += 1
                viewer.refresh(wanted, front, v, h)
            check(viewer.events[-len(B["publication"](v, h)):] == B["publication"](v, h), "native publication sequence")
            expected = dict(lineEdit_2=viewer.edit, scan_bytes=str(len(viewer.cells)), textBrowser=viewer.browser,
                            first_value_armed=truth(viewer.word(B["PANEL"] + 0x30, 1)), grid_published="true",
                            vertical_scroll=str(viewer.current_scroll[0]), horizontal_scroll=str(viewer.current_scroll[1]))
            if os == "linux":
                expected["selector_changed"] = truth(bool(viewer.selects))
                grids[wanted] = viewer.browser
            suite.add(f"B/{os}/{index}", "B", "complete grids and a previous completed PE buffer", ORIGINAL,
                      cap, expected, order=order, edits={"lineEdit_2": viewer.edit})
            if wanted == 2 and index == 1:
                edited = deepcopy(cap)
                edited["inputs"]["bank"] = B["NAMES"][0]
                suite.add(f"B/editor/{os}", "B", "public bank edit on a complete page", ORIGINAL, edited, expected,
                          override={"lineEdit_3": "2"}, edits={"lineEdit_3": "2", "lineEdit_2": viewer.edit})
            suite.source["B_" + os + "_complete_grid_refreshes"] += 1
        suite.pair(f"B/linux/{index}", f"B/windows/{index}", ["textBrowser"], wanted == producing)
        old_bank, old_producer = wanted, producing
    prior = dict(lineEdit_2="kept value", textBrowser=grids[0], vertical=17, horizontal=3)
    for armed in (False, True):
        for length in range(256):
            cap = bank_page("linux", 2, {2: pages[2][:length]}, dict(prior, first_value_armed=armed))
            seeded = bool(armed and length)
            expected = dict(lineEdit_2=digits["linux"][pages[2][0]] if seeded else prior["lineEdit_2"],
                            scan_bytes=str(length), first_value_armed=truth(armed and not seeded), grid_published="false",
                            textBrowser=prior["textBrowser"], vertical_scroll="17", horizontal_scroll="3")
            suite.add(f"B/short/{int(armed)}/{length}", "B", "all Linux short page lengths with both edit gates",
                      MODEL, cap, expected, raw={"textBrowser": "Previous display"})
    for prefix in range(257):
        cap = bank_page("windows", 3, {3: pages[3]}, dict(prior, first_value_armed=False), produced=3,
                       prefix=prefix, previous=0)
        cells = pages[3][:prefix] + pages[0][prefix:]
        expected = dict(lineEdit_2=prior["lineEdit_2"], producer_prefix=str(prefix), scan_bytes="256",
                        grid_published="true", textBrowser=B["grid_text"](cells), vertical_scroll="17", horizontal_scroll="3")
        suite.add(f"B/front/{prefix}", "B", "all bounded Windows producer prefixes", MODEL, cap, expected, order=order)
    suite.examples["B_complete_grids"] = {B["NAMES"][k]: digest(v.encode()) for k, v in grids.items()}


def track_c(suite, images):
    source = TR5["read_source"](images["windows"], images["linux"])
    rows = source["rows"]
    inputs = TR5["WIN"]["CAPTURES"]
    labels = TR5["LABELS"]
    all_edits = dict.fromkeys(TR5["WIN"]["EDITS"], "1")
    third = {"lineEdit_7": "1100", "lineEdit_21": " ", "lineEdit_13": "0"}
    series = (("opening", {}), ("later", {}), ("alternate", third), ("later", all_edits),
              ("opening", {"lineEdit_17": "2410"}))
    suite.source["C_setup_translation_bodies_replayed"] = sum(item["returned"] for item in source["initial_retranslate"].values())
    for os, key, base, target in (("windows", "pe", B["PE"], 0xce5520), ("linux", "elf", 0, 0x9ce260)):
        site = source["spans"][key + "_menu_named_constructor_call"]
        rva = int(site["rva"], 16)
        call = images[os].read(base + rva, site["size"])
        check(call[0] == 0xe8 and rva + 5 + struct.unpack("<i", call[1:])[0] == target, "named panel constructor call")
        suite.static_anchors["C_" + os + "_menu_call"] = dict(rva=hex(rva), bytes=call.hex(), target_rva=hex(target))
    for d2, alt in ((False, False), (True, True)):
        win = TR5["WindowsPanel"](images["windows"], d2, alt, rows)
        linux = TR5["LinuxPanel"](images["linux"], d2, alt, rows)
        history = []
        linux_instructions = 0
        for i, (sample, edits) in enumerate(series):
            win.view.begin()
            observed = win.invoke(i == 0, sample, edits)
            linux.refresh(i == 0, inputs[sample], None)
            suite.source["C_windows_complete_refreshes"] += 1
            suite.source["C_linux_complete_reference_refreshes"] += 1
            suite.source["C_windows_refresh_instructions"] += observed["original_instructions"]
            suite.source["C_linux_refresh_instructions"] += linux.instructions - linux_instructions
            linux_instructions = linux.instructions
            history.append(dict(inputs[sample], edits=edits))
            cap = envelope("mb2-named-refresh", dict(original_os="windows", responds_at_d2=d2,
                                                    responds_at_6c=alt, refreshes=list(history)))
            order = [event[1] for event in win.view.events if event[0] == "label"] + ["checkBox"]
            expected = dict(win.view.values, checkBox=truth(win.view.checked), first_refresh=truth(observed["gate_on_return"]),
                            sampled_edits=" ".join(observed["sampled_edits"]), queried_edits=" ".join(win.queries),
                            callback_order=" ".join(win.events), published_labels=str(win.labels),
                            completed_refreshes=str(i + 1), **win.clock_edits)
            suite.add(f"C/windows/{d2}/{i}", "C", "complete same-instance edit-gated refreshes", ORIGINAL,
                      cap, expected, order=order, raw={"first_refresh": truth(observed["initial_gate"])},
                      visible={"d1_5": True, "d1_6": d2})
            if i == 1:
                win_text = win.view.values["label_8"]
                linux_text = linux.view.values["label_8"]
                check(linux_text != win_text, "ordinary empty second refresh edition difference")
                suite.examples["C_empty_second_d2_" + truth(d2)] = dict(
                    windows_model_and_original_vcore0=win_text, linux_original_vcore0=linux_text,
                    windows_tmc=win.view.values["label_35"], linux_tmc=linux.view.values["label_35"])
            if i == 2:
                edited = deepcopy(cap)
                edited["inputs"]["refreshes"][-1]["edits"] = {}
                suite.add(f"C/editor/{d2}", "C", "public sparse edits over the original same-instance history", ORIGINAL,
                          edited, expected, override=edits, edits=edits, order=order)
                # All oracle callbacks above returned normally. Only the C++ capture requests a stop.
                for idx, event in enumerate(win.view.events):
                    tag = {"read": "checkbox/read", "checked": "checkbox/set"}.get(event[0], "label/" + event[1])
                    stopped = deepcopy(cap)
                    stopped["inputs"]["refreshes"][-1]["stop_before"] = tag
                    before = win.view.before[idx]
                    expected = dict(zip(labels, before[:-1]))
                    expected.update(checkBox=truth(before[-1]), published_labels=str(min(idx, len(labels))),
                                    enable_read_returned=truth(idx > len(labels)), checkbox_setter_returned="false",
                                    completed_refreshes=str(i))
                    suite.add(f"C/paused-publication/{d2}/{idx}", "C", "model timeout at each setter or Enable boundary",
                              MODEL, stopped, expected)
                stopped = deepcopy(cap)
                stopped["inputs"]["refreshes"][-1]["stop_before"] = "lineEdit_7/ec/5"
                previous = win.view.initial
                expected = dict(zip(labels, previous[:-1]))
                expected.update(checkBox=truth(previous[-1]), published_labels="0", completed_refreshes=str(i))
                suite.add(f"C/paused-acquisition/{d2}", "C", "model timeout before MC mode reply",
                          MODEL, stopped, expected)


LIFECYCLE_EVENTS = {"constructTimer", "startTimer", "otherTimerIdIgnored", "refreshBoundary", "clearSharedRun",
                    "readerAtSweep", "readerReturnedWithoutSweep", "readerFinishedAfterMockSweep", "killTimer", "destroyTimer"}
READER_EVENTS = {"readerAtSweep": "at-sweep", "readerReturnedWithoutSweep": "returned-without-sweep",
                 "readerFinishedAfterMockSweep": "finished-after-sweep"}


def track_d(suite, images, qt):
    attributes = D["qt_enums"](images["linux"])["WidgetAttribute"]
    checkpoints = ("opening", "before-tick", "edited-at-tick", "overlap", "survivor", "reopened")
    for os, abi in (("linux", "elf"), ("windows", "pe")):
        machine = D["Lifecycle"](images[os], abi, attributes, qt)
        events = []

        def snap(tag, w):
            wid = w["id"]
            form = machine.forms[wid - 1]
            font = form["controls"][2]["font"]
            relevant = [e for e in machine.events if e[0] == wid]
            boundaries = [e[2] for e in relevant if e[1] == "refreshBoundary"]
            parent = next(e[2] for e in relevant if e[1] == "constructTimer")
            readers = [READER_EVENTS[e[1]] for e in relevant if e[1] in READER_EVENTS]
            shown = w["visible"]
            expected = dict(window_number=str(wid), window_count=str(machine.ordinal), clock_ms=str(machine.now),
                            windowTitle=form["title"], window_state="shown" if shown else "destroyed",
                            form_size=" x ".join(str(n) for n in form["size"]), browser_font=font["fontFamily"],
                            font_points=str(font.get("fontPoints", "inherited")), timer_interval_ms=str(w["interval"]),
                            timer_callbacks=str(w["ticks"]), last_timeout_ms=str(boundaries[-1]) if boundaries else "",
                            timer_parent=parent, timer_active=truth(w["connected"]), reader_state=readers[-1] if readers else "absent")
            if os == "windows":
                expected["reader_run"] = truth(machine.word(D["PE"] + D["RUN"], 1))
                expected["reader_complete"] = truth(machine.word(D["PE"] + D["FINISHED"], 1))
            current = {machine.children[p]["name"]: machine.children[p].get("text", "") for p in w["controls"]}
            active_edits = {k: current[k] for k in ("lineEdit_3", "lineEdit", "lineEdit_2")} if shown else {}
            if shown:
                expected.update(current)
            geometry = {}
            for child in form["controls"]:
                x, y, width, height = child["geometry"]
                geometry[child["name"]] = f"{child['type']} ({x},{y} {width}x{height})"
            trace = []
            for row in machine.events:
                if row[1] in LIFECYCLE_EVENTS:
                    keep = row[:2] if row[1] in READER_EVENTS else row
                    trace.append([str(value) for value in keep])
            cap = envelope("ecram-viewer-lifecycle", dict(original_os=os, view_window=wid, events=list(events)))
            suite.add(f"D/{os}/{tag}", "D", "fresh windows, overlapping timers, close and reopen", ORIGINAL, cap,
                      expected, visible={k: bool(shown) for k in current}, raw=geometry, edits=active_edits, lifecycle=trace)
            if tag == "reopened":
                suite.examples[f"D_{os}_reopen"] = {k: expected[k] for k in
                    ("windowTitle", "timer_callbacks", "last_timeout_ms", "reader_state", "lineEdit_3", "lineEdit_2")}

        def open_window():
            events.append(dict(op="open"))
            return machine.open()

        def advance(to):
            events.append(dict(op="advance", to_ms=to))
            machine.advance(to - machine.now)

        def close(w):
            events.extend((dict(op="close", window=w["id"]), dict(op="delete", window=w["id"])))
            machine.close(w)

        first = open_window()
        snap("opening", first)
        machine.timer_event(first, first["id"] + 40)
        events.append(dict(op="other-timer", window=first["id"]))
        advance(1999)
        snap("before-tick", first)
        advance(2000)
        machine.edit(first)
        events.append(dict(op="edit", window=first["id"], fields={"lineEdit_3": "2", "lineEdit": "10", "lineEdit_2": "9A"}))
        snap("edited-at-tick", first)
        advance(2750)
        second = open_window()
        advance(4750)
        snap("overlap", second)
        close(first)
        advance(6750)
        snap("survivor", second)
        close(second)
        third = open_window()
        advance(8750)
        snap("reopened", third)
        close(third)
        suite.source[f"D_{os}_healthy_process_sessions"] = 1
        suite.source[f"D_{os}_viewer_opens"] = machine.calls["show"]
        suite.source[f"D_{os}_refresh_callbacks"] = machine.calls["gridBoundary"]
        suite.source[f"D_{os}_viewer_destructions"] = machine.calls["widgetDtor"]
        for pc, n in machine.executed.items():
            bucket = "bundled_qt" if machine.where[pc].startswith("Qt5Core.") else "executable"
            suite.source[f"D_{os}_{bucket}_instruction_executions"] += n
    for checkpoint in checkpoints:
        fields = ["timer_callbacks", "lineEdit_3", "lineEdit", "lineEdit_2", "last_timeout_ms"]
        suite.pair("D/linux/" + checkpoint, "D/windows/" + checkpoint, fields, True)
    for key in ("windowTitle", "browser_font", "font_points", "timer_parent", "reader_state"):
        suite.pair("D/linux/reopened", "D/windows/reopened", [key], False)


def refusals(suite):
    for action, (good, projection, track) in suite.healthy.items():
        group = "reject incomplete envelope or wrong board and decode the next complete capture"
        suite.add("reject/truncated/" + action, track, group, MODEL, encode(good)[:-1], reject=True)
        suite.add("reject/identity/" + action, track, group, MODEL, dict(good, dmi_product="Other board"), reject=True)
        suite.add("retry/" + action, track, group, MODEL, good, projection)
    c, _, _ = suite.healthy["mb2-named-refresh"]
    changed = deepcopy(c)
    changed["inputs"]["original_os"] = "linux"
    suite.add("reject/linux-edit-gated-C", "C", "unsupported edition for the Windows acquisition action",
              MODEL, changed, reject=True)
    changed = deepcopy(c)
    changed["inputs"]["refreshes"][0]["stop_before"] = "absent-return"
    suite.add("reject/unknown-stop", "C", "reject an absent callback after constructing fields", MODEL, changed, reject=True)
    page = B["fixed_page"](0)
    prior = dict(first_value_armed=False, lineEdit_2="saved", textBrowser="saved", vertical=3, horizontal=1)
    short = bank_page("windows", 0, {0: page}, prior, prefix=15, previous=0)
    short["inputs"]["windows_sweep"]["previous_hex"] = page[:-1].hex()
    suite.add("reject/short-previous-buffer", "B", "reject incomplete previous Windows front buffer",
              MODEL, short, reject=True)
    good, _, _ = suite.healthy["ecram-viewer-lifecycle"]
    pending = deepcopy(good)
    pending["inputs"]["events"].append(dict(op="close", window=1))
    suite.add("D/accepted-close-pending", "D", "hold or refuse operations while deletion is pending", MODEL,
              pending, dict(window_state="delete-pending", timer_callbacks="0"), visible={"lineEdit_3": False})
    suite.add("reject/edit-of-closed-viewer", "D", "hold or refuse operations while deletion is pending", MODEL,
              pending, override={"lineEdit_3": "2"}, reject=True)
    pending["inputs"]["events"].append(dict(op="advance", to_ms=2000))
    suite.add("D/timer-before-deferred-delete", "D", "hold or refuse operations while deletion is pending", MODEL,
              pending, dict(window_state="delete-pending", timer_callbacks="1", timer_active="true"))
    pending["inputs"]["events"].extend((dict(op="delete", window=1), dict(op="advance", to_ms=4000)))
    suite.add("D/no-timer-after-deferred-delete", "D", "hold or refuse operations while deletion is pending", MODEL,
              pending, dict(window_state="destroyed", timer_callbacks="1", timer_active="false"))
    good, _, _ = suite.healthy["tmc-slot5-service-1405"]
    suite.add("reject/edit-of-read-only-slot", "A", "read-only 1405 observations refuse edits",
              MODEL, good, override={"lineEdit_17": "2150"}, reject=True)


def run(args):
    elf_path = args.elf or B["Member"](args.linux_zip)
    spec = B["SHARED"]
    images = {"linux": B["Image"](elf_path, spec["ELF_SHA"]),
              "windows": B["Image"](args.windows, spec["PE_SHA"])}
    qt = B["Image"](args.qt_core or args.windows.with_name("Qt5Core.dll"), spec["QT_SHA"])
    fw = A["R4"]["firmware"](args.cap)[0]
    suite = Suite()
    track_a(suite, fw, images)
    track_b(suite, images, elf_path)
    track_c(suite, images)
    track_d(suite, images, qt)
    refusals(suite)
    comparison = suite.compare(args.probe)
    primary_counts = [
        "A_linux_host_packings", "A_windows_host_packings", "A_1405_apply_sessions",
        "A_1405_startup_sessions", "A_1405_fallback_sessions", "A_1405_service_sessions",
        "B_linux_complete_grid_refreshes", "B_windows_complete_grid_refreshes", "B_windows_complete_worker_sweeps",
        "C_linux_complete_reference_refreshes", "C_windows_complete_refreshes",
        "D_linux_healthy_process_sessions", "D_windows_healthy_process_sessions"]
    return dict(schema="octool.r7.wrx90.edition.v1", round="R7", platform=BOARD, track="edition differential",
                baseline="ef08469", hardware_accessed=False, actions=sorted(suite.healthy),
                sources=dict(linux_elf=spec["ELF_SHA"], windows_pe=spec["PE_SHA"], qt_core=spec["QT_SHA"],
                             capsule_1405=A["R4"]["CAP_SHA"], embedded_mbec=digest(fw)),
                source_coordinates={
                    "A": "ELF RVA 0x9ceb5c and PE RVA 0xce6241 to their two writer ABI boundaries. "
                         "MBEC CODE 0x2030 to mode stop, 0x800b and 0xb0b8 to 0xdf3f.",
                    "B": "ELF grid 0x698c20, method 0 at 0xa77f50. PE grid 0xcb44d0, complete worker 0xcb4f90.",
                    "C": "PE ctor 0xce5520, method 0 at 0xd9dcc0, refresh 0xce67a0, publication 0xce70ca. "
                         "ELF ctor 0x9ce260, method 0 at 0xa79950, refresh 0x9cd670.",
                    "D": "Menus ELF 0x8e6ee0 and PE 0xbe1720. Timers ELF 0x153a500 and bundled Qt5Core "
                         "RVA 0x1f69a0. PE reader 0xcb4f90 and deleting destructor 0xcb4160."},
                method="Original expectations are collected from freshly executed, SHA-pinned application/Qt instruction "
                       "windows with fixed successful input callbacks or from the isolated 1405 interpreter. The C++ probe "
                       "consumes complete serialized captures and reports BoardPanelResult from the ordinary capture and edit APIs. "
                       "Groups marked bounded-model-only send short, held or denied inputs solely to the capture product. "
                       "Per-group receipts hash the ordered case names, assertion counts and checked projections.",
                original_runs_and_instructions=dict(sorted(suite.source.items())), source_only_anchors=suite.static_anchors,
                source_only_anchor_count=len(suite.static_anchors),
                original_run_accounting=dict(
                    primary_behavior_runs=sum(suite.source[key] for key in primary_counts),
                    supporting_formatter_runs=suite.source["B_digit_formatter_invocations"] + suite.source["B_row_formatter_invocations"],
                    supporting_form_translation_runs=suite.source["C_setup_translation_bodies_replayed"],
                    included_primary_counters=primary_counts,
                    units="One source execution for each completed host packing, firmware path, grid refresh, worker sweep, "
                          "named-board refresh, or lifecycle process sequence. The two hosts share one 1405 replay per edit. "
                          "Open/close counts, nested callbacks and instructions are separate measurements."),
                published_examples=suite.examples, **comparison,
                limits=["The archived run used the existing public APIs in a private ef08469 dispatcher with six WRX90E rows; "
                        "system GUI and CLI registration acceptance is measured by integration.",
                        "C's Windows edit-gated acquisition has a complete Linux original reference. Its Linux observations "
                        "are comparison-only because this action accepts Windows captures. The Linux second empty edit "
                        "refresh sampled a new Vcore0 value while the Windows UI retained the earlier value.",
                        "Simulated Qt text, object storage, scrollbar positions, clock advancement and complete worker delivery "
                        "do not measure live scheduling. Source and negative model counts are separate. Electrical transfers, "
                        "physical voltage, real transport error propagation and oscillator rate were not measured."])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    parser.add_argument("--elf", type=Path)
    parser.add_argument("--linux-zip", type=Path, default=A["DEFAULT_ZIP"])
    parser.add_argument("--windows", type=Path, default=A["DEFAULT_PE"])
    parser.add_argument("--qt-core", type=Path)
    parser.add_argument("--cap", type=Path, default=A["DEFAULT_CAP"])
    output = parser.add_mutually_exclusive_group(required=True)
    output.add_argument("--output", type=Path)
    output.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = run(args)
    if args.output:
        args.output.write_bytes((json.dumps(report, indent=2, ensure_ascii=False) + "\n").encode())
    else:
        check(json.loads(args.check.read_bytes()) == report, "edition report differs")
    print(json.dumps(report["counts"], sort_keys=True))


if __name__ == "__main__":
    main()

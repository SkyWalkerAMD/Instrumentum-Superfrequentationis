#!/usr/bin/env python3
"""Check the shared WRX90E/TRX50 menu, publication and firmware boundaries.

--probe is r6-workstation-boundary-probe.cpp linked with cli/json.cpp and
the same registered octool_core archive passed to --core-library. Fixed
successful original calls supply the oracle. Rejected inputs go only to C++.
"""

import argparse
from collections import Counter
from copy import deepcopy
from dataclasses import dataclass, field, replace
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import tempfile
from zipfile import Path as ZipPath, ZipFile


TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parents[1]
G = runpy.run_path(str(TOOLS / "replay-r7-global-route.py"))
T = runpy.run_path(str(TOOLS / "check-r7-trx50-edition.py"))
W = runpy.run_path(str(TOOLS / "check-r7-wrx90-edition.py"))
D = T["D"]
A = W["A"]
BOARDS = {"wrx90e": "Pro WS WRX90E-SAGE SE", "trx50": "Pro WS TRX50-SAGE WIFI"}
LOWER = "Pro WS trx50-SAGE WIFI"
MAKER = "ASUSTeK COMPUTER INC."
ACTION = "actionAM5_MB_2"


def equal(actual, expected, location):
    if actual != expected:
        raise ValueError(f"{location}: {actual!r} != {expected!r}")


def compact(data):
    return json.dumps(data, ensure_ascii=True, sort_keys=True, separators=(",", ":"))


def digest(data):
    return hashlib.sha256(data).hexdigest()


def fingerprint(data):
    return digest(compact(data).encode())


def text(value):
    if value is None:
        return "Unobserved"
    return str(value).lower() if isinstance(value, bool) else str(value)


def fixture(name):
    return json.loads((ROOT / "analysis/fixtures" / (name + ".json")).read_bytes())


def envelope(board, action, inputs, product=None, vendor=0x1022):
    return dict(schema=1, board=board, action=action, inputs=inputs,
                dmi_product=product or BOARDS[board], pci_vendor=vendor)


@dataclass
class Case:
    name: str
    capture: dict
    panel: str | None
    display: dict = field(default_factory=dict)
    raw: dict = field(default_factory=dict)
    visible: dict = field(default_factory=dict)
    edits: dict = field(default_factory=dict)
    order: tuple = ()
    overrides: dict | None = None
    fallback_trace: list | None = None

    def line(self):
        line = compact(self.capture)
        if self.overrides is not None:
            line += "\t" + compact(self.overrides)
        return line

    def verify(self, result):
        if self.panel is None:
            equal((result["error"] < 0, result["fields"], result["labels"], result["edits"]),
                  (True, [], [], {}), self.name + " rejected without partial state")
            return 0
        equal((result["error"], result["panel"]), (0, self.panel), self.name)
        fields = result["fields"]
        equal(len(result["labels"]), len(fields), self.name + " caption count")
        checks = 0
        for wants, column in ((self.raw, 1), (self.display, 2), (self.visible, 3)):
            for key, wanted in wants.items():
                values = [row[column] for row in fields if row[0] == key]
                equal(values, [wanted], self.name + "/" + key)
                checks += 1
        for key, value in self.edits.items():
            equal(result["edits"].get(key), value, self.name + "/edit/" + key)
            checks += 1
        if self.order:
            order = [row[0] for row in fields if row[0] in self.order]
            equal(order, list(self.order), self.name + " widget order")
            checks += len(order)
        if self.fallback_trace is not None:
            equal(T["feedback_output"](result), self.fallback_trace, self.name + " fallback callbacks")
            checks += len(self.fallback_trace)
        return checks


class Suite:
    def __init__(self):
        self.cases = {}
        self.original = Counter()
        self.pairs = []
        self.events = Counter()

    def add(self, case):
        equal(case.name in self.cases, False, "unique case " + case.name)
        self.cases[case.name] = case
        return case

    def rejected(self, name, capture, overrides=None):
        self.add(Case(name, capture, None, overrides=overrides))


def symbol_links(archive, nm, ar, objdump, scratch):
    output = subprocess.check_output([nm, "-A", "-C", "-g", str(archive)], encoding="utf-8")
    names = ("publishTr5Mb2Readings", "decodeR7Wrx90C", "decodeR7Trx50D")
    entries = {name: [] for name in names}
    for line in output.splitlines():
        match = re.search(r"([^:/\\()]+\.cpp)\.(?:obj|o)\)?:\s*(?:[0-9a-fA-F]+\s+)?"
                          r"([TUW])\s+octool::core::(\w+)\(", line)
        if match and match[3] in entries:
            entries[match[3]].append([match[1], match[2]])
    for rows in entries.values():
        rows.sort()
    equal(entries[names[0]], [["r7_trx50_d.cpp", "U"], ["r7_wrx90_c.cpp", "T"]], names[0])
    for name, module in zip(names[1:], ("r7_wrx90_c.cpp", "r7_trx50_d.cpp")):
        equal(entries[name], [["board_panel.cpp", "U"], [module, "T"]], name)
    members = subprocess.check_output([ar, "t", str(archive)], encoding="utf-8").splitlines()
    callers = []
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as directory:
        for source in ("r7_wrx90_c.cpp", "r7_trx50_d.cpp"):
            selected = [m for m in members if Path(m).name in (source + ".obj", source + ".o")]
            equal(len(selected), 1, source + " archive member")
            obj = Path(directory) / Path(selected[0]).name
            obj.write_bytes(subprocess.check_output([ar, "p", str(archive), selected[0]]))
            disassembly = subprocess.check_output([objdump, "-dr", str(obj)], encoding="utf-8").splitlines()
            branches = [disassembly[i - 1] for i, line in enumerate(disassembly) if i and names[0] in line and
                        re.search(r"(?:REL32|R_X86_64_(?:PLT32|PC32))\s+", line)]
            direct = [ins for ins in branches if re.search(r"\b(?:e8|e9)(?: [0-9a-f]{2}){4}\s+(?:callq?|jmpq?)\s", ins)]
            if not direct:
                raise ValueError(f"{source} lacks a direct branch to the shared publisher in this x86-64 archive")
            callers.append(source)
    return {"external_symbols": entries, "direct_native_calls_to_publisher_from": callers}


@dataclass(frozen=True)
class Profile:
    name: str
    product: str
    identity: str | None
    vendor: int = 0x1022
    bdf: int = -1
    shimada: bool = False
    device: int = 0
    flag: bool = False
    manufacturer: str = MAKER


PROFILES = (
    Profile("wrx90-canonical", BOARDS["wrx90e"], "wrx90e"),
    Profile("trx50-canonical", BOARDS["trx50"], "trx50"),
    Profile("wrx90-before-fallback", BOARDS["wrx90e"], "wrx90e", 0x1002, 0x106, True, 0x14a4, True),
    Profile("trx50-before-fallback", BOARDS["trx50"], "trx50", 0x1022, 0, False, 0x14a4),
    Profile("wrx90-sku-suffix", "Pro WS WRX90E-SAGE SE Rev 1", "wrx90e"),
    Profile("trx50-sku-suffix", "Pro WS TRX50-SAGE WIFI A", "trx50", 0x1002),
    Profile("both-tokens", "TRX50 / WRX90E", "wrx90e"),
    Profile("brand-in-product", "ROG Pro WS TRX50-SAGE WIFI", "trx50", manufacturer="asustek computer inc."),
    Profile("brand-in-manufacturer", BOARDS["wrx90e"], "wrx90e", manufacturer="ROG"),
    Profile("lower-bdf-device", LOWER, None, 0x1022, 0x106, False, 0x14a4),
    Profile("mixed-shimada-flag", "Pro WS WrX90E-SAGE SE", None, 0x1002, -1, True, 0, True),
    Profile("mixed-device-vendor", "Pro WS TrX50-SAGE WIFI", None, 0x1002, 0x106, False, 0x14a4),
    Profile("short-token", "Pro WS WRX90-SAGE SE", None),
    Profile("other-amd", "ProArt X870E-CREATOR WIFI", None, 0x1022, -1, False, 0x14d8),
    Profile("intel-normal-menu", "Pro WS W790-ACE", None, 0x8086),
)


def menu_witnesses(suite, elf, pe):
    menu = G["MENU"]
    fixture_code = menu["load_fixture"]()
    for fn in fixture_code["functions"]:
        equal(elf.read(fn["address"], fn["size"]), bytes.fromhex(fn["code_hex"]), fn["symbol"])
    result = []
    for abi, img in (("elf", elf), ("pe", pe)):
        windows = abi == "pe"
        image = G["Image"](abi, img.data)
        bindings, _ = G["menus"](image)
        suite.original[f"{abi}_menu_attachment"] += 1
        action = bindings[ACTION]
        for index, p in enumerate(PROFILES):
            # Each edition reads an ordinary, complete Type 2 record. Alternate
            # string-table ordering catches a product/manufacturer index swap.
            reverse = index % 2 == 1
            inputs = dict(product=p.product, manufacturer=p.manufacturer, vendor=p.vendor, vrm=1,
                          tr5_bdf=p.bdf, shimada=p.shimada, device=p.device,
                          pe_tr5_flag=int(p.flag), pe_gnr_at_filter=0)
            identity = {key: G["identity_field"](image, p.manufacturer.encode(), p.product.encode(), key, reverse)
                        for key in ("manufacturer", "product")}
            suite.original[f"{abi}_smbios_getter"] += len(identity)
            equal(identity, {"manufacturer": p.manufacturer, "product": p.product}, p.name + " original SMBIOS")
            gate = G["gate"](image, fixture_code, identity["product"], identity["manufacturer"], 1)
            equal(gate["accepted"], True, p.name + " normal admission")
            visibility = G["visibility"](image, bindings, dict(inputs, accepted=gate["accepted"]))
            equal(visibility["outcome"], "ready", p.name + " original startup")
            suite.original[f"{abi}_admission"] += 1
            suite.original[f"{abi}_menu_filter"] += 1
            reachable = visibility["actions"][ACTION]["reachable"]
            windows_shown = []
            if reachable:
                if windows:
                    called = G["pe_amd_menu"](image, inputs)
                    equal(called["outcome"], "returned", p.name + " PE menu")
                    windows_shown = [[w["panel"], w.get("title"), w.get("member_38"), w["constructor_call"]]
                                     for w in called["windows"]]
                else:
                    m = menu["MenuMachine"](fixture_code, dict(inputs, board=p.product))
                    equal(m.run(menu["AMD"])["outcome"], "returned", p.name + " ELF menu")
                    for w in m.panels:
                        equal(w["show_calls"], 1, p.name + " original show")
                        windows_shown.append([w["panel"], w.get("window_title"), w.get("member_0x38_at_show"),
                                              hex(w["call_site"])])
                suite.original[f"{abi}_visible_board_menu"] += 1
            equal(reachable, p.vendor in (0x1022, 0x1002), p.name + " visible AMD board action")
            if p.identity:
                equal([w[0] for w in windows_shown], ["tr5_mb2"], p.name + " shared named constructor")
            elif reachable:
                fallback = ((p.vendor == 0x1022 and p.device == 0x14a4) or p.flag) if windows else (p.bdf >= 0 or p.shimada)
                equal([w[0] for w in windows_shown], ["tr5_mb", "am5_vrm_module", "am5_vrm_module"]
                      if fallback else ["am5_mb3"], p.name + " ordinary fallback or other AMD window")
            probes = (dict(windows_admission_block=False, windows_admission_nvl=False,
                           pci_device=p.device, windows_tr5_flag=p.flag) if windows else
                      dict(linux_tr5_found=p.bdf >= 0, linux_shimada=p.shimada))
            probes["vrm_code"] = 1
            type2 = dict(product_index=1 if reverse else 2, manufacturer_index=2 if reverse else 1,
                         strings=[p.product, p.manufacturer] if reverse else [p.manufacturer, p.product])
            cap = dict(schema=1, board="global", action="menu-route", pci_vendor=p.vendor,
                       inputs=dict(edition="windows" if windows else "linux", smbios_type2=type2,
                                   selected_action=ACTION, invocation="menu", probes=probes))
            expected = dict(identity_source="SMBIOS Type 2", dmi_product=identity["product"],
                            dmi_manufacturer=identity["manufacturer"], admission="accepted",
                            admission_reads=", ".join(gate["identity_reads"] + ["checkvrm"] * gate["vrm_probes"]),
                            normal_menu="reachable" if reachable else "hidden", menu_action=ACTION,
                            menu_caption=action["caption"], menu_owner=action["menu"], invocation="menu",
                            slot_boundary="windows shown" if reachable else "not invoked",
                            window_count=str(len(windows_shown)))
            for i, (panel, title, selector, _) in enumerate(windows_shown, 1):
                expected[f"window_{i}"] = panel
                if title:
                    expected[f"window_{i}_title"] = title
                    expected[f"window_{i}_selector"] = str(selector)
            suite.add(Case(f"route/{abi}/{p.name}", cap, "MainWindow", display=expected))
            result.append(dict(edition=abi, profile=p.name, product=p.product, manufacturer=p.manufacturer,
                               vendor=hex(p.vendor), admission_reads=gate["identity_reads"], vrm_probes=gate["vrm_probes"],
                               fallback_observations=[hex(p.device), p.flag] if windows else [p.bdf, p.shimada],
                               reachable=reachable, windows=windows_shown))
    return result


def check_native_view(view, abi, source, readings, enable):
    checkbox = source["checkbox"]
    setter = "pe_set" if abi == "pe" else ("elf_set_true" if enable & 8 else "elf_set_false")
    sites = [row[abi + "_set"] for row in source["rows"]] + [checkbox[abi + "_read"], checkbox[setter]]
    view.verify(readings, enable, sites)


def named_witnesses(suite, elf, pe):
    source = D["read_source"](pe, elf)
    for abi, body in source["initial_retranslate"].items():
        equal(body["returned"], True, abi + " initial captions")
        suite.original[abi + "_retranslate"] += 1
    labels = tuple(row["widget"] for row in source["rows"])
    order = labels + ("checkBox",)
    levels = runpy.run_path(str(TOOLS / "replay-r4-trx50-second-apply.py"))["LEVELS"]
    clock_bytes = {"a": ([0, 0, 0, 0, 100], [0, 0, 0, 0, 80]),
                   "b": ([0, 0, 0, 0, 80], [0, 0, 0, 0, 100])}
    samples = {"a": {**D["CAPTURES"]["display-a"], "clocks": [100, 125, 101]},
               "b": {**D["CAPTURES"]["display-b"], "clocks": [125, 100, 103]}}
    D["WIN"]["CAPTURES"].update(samples)
    # Each board owns its two original ABI instances and its own previous view.
    # Different clock probes, load-line controllers, sensor data and Enable
    # make an accidental carryover visible even though both call the same code.
    configurations = {"wrx90e": (True, False), "trx50": (False, True)}
    schedule = (
        ("wrx90e", "a", {}), ("trx50", "b", {}),
        ("wrx90e", "b", {}), ("trx50", "a", {"lineEdit_5": "1100", "lineEdit_8": "6"}),
        ("wrx90e", "b", {"lineEdit_13": "4", "lineEdit_21": "12"}),
        ("trx50", "b", {"lineEdit_13": "7"}),
    )
    panels, histories, prior = {}, {}, {}
    for board, (d2, alternate) in configurations.items():
        panels[board] = (D["WindowsPanel"](pe, d2, alternate, source["rows"]),
                         T["NamedLinux"](elf, d2, alternate, source["rows"]))
        histories[board] = []
    witnesses, opens, snapshots = [], {}, {}
    for board, sample_name, edits in schedule:
        d2, alt = configurations[board]
        windows, linux = panels[board]
        sample = samples[sample_name]
        enable = sample["enable"]
        history = histories[board]
        step = len(history)
        opening = step == 0
        history.append(dict(deepcopy(sample), edits=edits))
        windows.view.begin()
        observed = windows.invoke(opening, sample_name, edits)
        linux.refresh(opening, sample, None)
        readings = observed["cache_at_shared_publication"]
        check_native_view(windows.view, "pe", source, readings, enable)
        check_native_view(linux.view, "elf", source, linux.view.values, enable)
        for abi, view in (("elf", linux.view), ("pe", windows.view)):
            suite.original[f"{abi}_named_" + ("constructor" if opening else "refresh")] += 1
            suite.events.update(f"{abi}_{kind}" for kind, _, _ in view.events)
        equal(windows.view.initial, snapshots.get(board, windows.view.initial), board + " preserved native view")
        if opening:
            equal(windows.view.initial, [row["setup_text"] for row in source["rows"]] + [None], board + " fresh form")
        snapshots[board] = windows.view.snapshot()
        linux_cap = T["named_linux_capture"](sample, d2, alt, levels, clock_bytes[sample_name])
        linux_cap.update(board=board, dmi_product=BOARDS[board])
        linux_expected = {**linux.view.values, **linux.clock_values, "checkBox": text(linux.view.checked)}
        elf_case = suite.add(Case(f"named/{board}/{step}/elf", linux_cap, "tr5_mb2", display=linux_expected,
                                  visible={"d1_5": True, "d1_6": d2}, order=order))
        views = windows.view.before + [windows.view.snapshot()]
        equal(len(views), 17, board + " callback observations before and after all events")
        for n, view in enumerate(views):
            acquiring = dict(original_os="windows", responds_at_d2=d2, responds_at_6c=alt,
                             refreshes=deepcopy(history))
            if n < 16:
                stop = ("label/" + labels[n] if n < 14 else ("checkbox/read" if n == 14 else "checkbox/set"))
                acquiring["refreshes"][-1]["stop_before"] = stop
            publishing = dict(original_os="windows", readings=readings, completed_events=n)
            if n >= 15:
                publishing["enable"] = enable
            if board in prior:
                publishing["previous"] = prior[board]
            display = dict(zip(order, map(text, view), strict=True))
            display.update(published_labels=str(min(n, 14)), enable_read_returned=text(n >= 15),
                           checkbox_setter_returned=text(n == 16), first_refresh=text(opening and n < 16))
            raw = {key: str(readings[key]) for key in labels}
            raw.update(checkBox=str(enable) if n >= 15 else "No current read return", first_refresh=text(opening))
            pe_case = suite.add(Case(f"named/{board}/{step}/pe-{n}",
                                     envelope(board, "mb2-named-refresh", acquiring), "tr5_mb2",
                                     display={**display, **observed["clock_edits_on_return"],
                                              "completed_refreshes": str(step + int(n == 16))},
                                     raw=raw, visible={"d1_5": True, "d1_6": d2}, edits=edits, order=order))
            pub_case = suite.add(Case(f"publisher/{board}/{step}/{n}",
                                      envelope(board, "mb2-named-publication", publishing), "tr5_mb2",
                                      display=display, raw=raw, order=order))
            suite.pairs.append((pe_case.name, pub_case.name))
        # Exercise the registered editor entry on the high-index widget, in
        # addition to a JSON capture carrying the same actual edit observation.
        if "lineEdit_13" in edits:
            edited_cap = deepcopy(pe_case.capture)
            del edited_cap["inputs"]["refreshes"][-1]["edits"]["lineEdit_13"]
            suite.add(replace(pe_case, name=f"edit/{board}/last-rail", capture=edited_cap,
                              overrides={"lineEdit_13": edits["lineEdit_13"]}))
        if opening:
            opens[(board, "elf")] = elf_case
            opens[(board, "pe")] = pe_case
        prior[board] = dict(readings=dict(readings), enable=enable)
        witnesses.append(dict(board=board, step=step, sample=sample_name, edits=edits, responds_at_d2=d2,
                              responds_at_6c=alt, elf_labels=list(linux.view.values.values()),
                              pe_labels=list(windows.view.values.values()), enable_byte=enable,
                              checked=windows.view.checked, pe_callback_states_sha256=fingerprint(views),
                              pe_sampled_edits=observed["sampled_edits"]))
    # Both opening states and both corresponding subsequent states differ.
    for i in (0, 2, 4):
        equal(witnesses[i]["pe_labels"] != witnesses[i + 1]["pe_labels"], True, "distinguishable native windows")
    sources = dict(order=list(order), published_label_sites=[{k: row[k] for k in ("widget", "elf_set", "pe_set")}
                                                           for row in source["rows"]],
                   enable={k: v for k, v in source["checkbox"].items() if k.endswith(("_read", "_test", "_set",
                                                                                     "_true", "_false"))},
                   spans=source["spans"])
    return opens, witnesses, sources


def fallback_witnesses(suite, elf, pe):
    c = T["C"]
    inventory = json.loads((ROOT / "docs/validation/r7-trx50-inventory.json").read_bytes())["panels"]["tr5_mb"]
    ordinary = fixture("r7-trx50-c-windows-refresh")["inputs"]
    cases, witnesses = {}, []
    for abi, image in (("elf", elf), ("pe", pe)):
        panel = c["Window"](image, abi, inventory, None)
        for sixc, d2 in ((False, False), (True, True)):
            hidden = panel.visibility(d2, sixc)
            suite.original[f"{abi}_fallback_visibility"] += 1
            trace, state = panel.run(sixc=sixc, d2=d2, mask=0x10, slot=0, enabled=sixc,
                                     prior={"label_48": "TMC", "label_49": "Core1 Offset"})
            suite.original[f"{abi}_fallback_refresh"] += 1
            equal(panel.helper_counts["uint"], 0, "read-only fallback refresh")
            inputs = dict(probe_6c=sixc, responds_at_d2=d2, edits=dict(panel.edits),
                          readbacks=dict(c["CAPTURED"]), enable_byte=8 if sixc else 0,
                          clock_readbacks=ordinary["clock_readbacks"], upper_display_mv=ordinary["upper_display_mv"])
            expected = trace + [["offset cell", k, state[k]] for k in c["OFFSET_CONTROLS"]]
            expected.append(["CLK0 visible", "d1_6" not in hidden, "label_45" not in hidden])
            expected.extend(["retained edit", k, state[k]] for k in c["EDITS"])
            case = suite.add(Case(f"fallback/{abi}/{int(sixc)}", T["capture"]("fallback-vrm-refresh", inputs,
                                  edition=abi), "tr5_mb", fallback_trace=expected))
            cases[abi] = case
            witnesses.append(dict(edition=abi, responds_at_6c=sixc, responds_at_d2=d2,
                                  publications=sum(row[0] == "publish" for row in trace),
                                  reads=sum(row[0] == "read" for row in trace),
                                  last_two_offsets=[row[1:] for row in trace if row[0] == "publish" and
                                                    row[1] in ("label_47", "label_49")],
                                  trace_sha256=fingerprint(expected)))
    return cases, witnesses


def compare_menu_actions(suite, menus, named, fallback):
    by_name = {p.name: p for p in PROFILES}
    for row in menus:
        abi, p = row["edition"], by_name[row["profile"]]
        primary = row["windows"][0][0] if row["windows"] else None
        for board in BOARDS:
            normal = named[(board, abi)]
            cap = dict(normal.capture, dmi_product=p.product, pci_vendor=p.vendor)
            key = f"dispatch/{abi}/{p.name}/{board}"
            if primary == "tr5_mb2" and board == p.identity:
                suite.add(replace(normal, name=key, capture=cap))
            else:
                suite.rejected(key, cap)
        normal = fallback[abi]
        cap = deepcopy(normal.capture)
        cap.update(dmi_product=p.product, pci_vendor=p.vendor)
        cap["inputs"].update(dict(tr5_bdf=p.bdf, shimada=p.shimada) if abi == "elf" else
                             dict(root_device_id=p.device, tr5_menu_flag=p.flag))
        key = f"dispatch/{abi}/{p.name}/fallback"
        if primary == "tr5_mb":
            suite.add(replace(normal, name=key, capture=cap))
        else:
            suite.rejected(key, cap)


def firmware_witnesses(suite, elf, pe, capsule):
    fw = A["R4"]["firmware"](capsule)[0]
    hex_value = W["hex_value"]
    cases = []
    cap = fixture("r7-wrx90-a-startup-1405")
    inputs = cap["inputs"]
    row = A["startup_case"](fw, inputs["mode"], inputs["page0"], inputs["page1"])
    suite.original["mbec_checked_startup"] += 1
    want = dict(tmc_slot_active=hex_value(row["active"], 4), tmc_startup_stop=hex_value(int(row["stop"], 16), 4))
    want.update({f"tmc_gpio_{address:04X}": hex_value(value, 2) for address, value in
                 zip(A["PORT0"] + A["PORT1"], row["after"][0] + row["after"][1], strict=True)})
    cases.append(Case("firmware/startup", cap, "tr5_mb2", display=want))
    cap = fixture("r7-wrx90-a-service-1405")
    inputs = cap["inputs"]
    row = A["service_case"](fw, inputs["phase"], inputs["active_word"], inputs["queued_word"], inputs["slot4_pending"])
    suite.original["mbec_pending_service"] += 1
    want = dict(tmc_slot_active=hex_value(row["active_after"], 4), tmc_slot_target=hex_value(row["queued"], 4),
                tmc_request_word=hex_value(row["mirror"], 4), tmc_pending_mask=hex_value(row["pending_after"], 2),
                tmc_service_writes=" ".join(f"0x{address:04X}=0x{byte:02X}" for address, byte in row["writes"]))
    cases.append(Case("firmware/service", cap, "tr5_mb2", display=want))
    for edition, image in (("linux", elf), ("windows", pe)):
        cap = fixture("r7-wrx90-a-apply-1405")
        inputs = cap["inputs"]
        inputs["original_os"] = edition
        pair, _ = W["host_pair"](image, edition, int(inputs["lineEdit_17"]))
        suite.original[edition + "_host_packing"] += 1
        display, _ = W["apply_observation"](fw, pair, inputs["phase"])
        suite.original["mbec_apply_readback_service"] += 1
        cases.append(Case("firmware/apply-" + edition, cap, "tr5_mb2", display=display))

    # Older shared first-apply is valid on either named board. Add each
    # optional 1405 member separately so a mismatch tests the firmware scope.
    cap = fixture("board-wrx90e-tmc-init-1405")
    legacy = cap["inputs"]["tmc_firmware_1405"]
    del legacy["runtime"]
    want = {"tmc_firmware_1405." + key: hex_value(legacy[member], width)
            for key, member, width in (("active", "active_word", 4), ("queued", "queued_word", 4),
                                       ("pending", "pending_mask", 2), ("flags", "service_flags", 2))}
    cases.append(Case("firmware/legacy-preserved-inputs", cap, "tr5_mb2", display=want))
    cap = fixture("r6-wrx90-timer-borrow-1405")
    timer = cap["inputs"]["tmc_peripherals_1405"]["timer_borrow"]
    timer["counts"] = 32
    row = A["R6"]["borrow"](fw, **timer)
    equal(row["returned"], True, "ordinary Timer0 service completed")
    suite.original["mbec_legacy_timer_return"] += 1
    want = {"tmc_peripherals_1405." + key: hex_value(value, 4 if key == "counter" else 2)
            for key, value in row["after"].items()}
    cases.append(Case("firmware/legacy-timer", cap, "tr5_mb2", display=want))
    stripped = deepcopy(cap)
    del stripped["inputs"]["tmc_peripherals_1405"]
    for board, product in BOARDS.items():
        suite.add(Case("firmware/unprofiled/" + board, dict(stripped, board=board, dmi_product=product),
                       "tr5_mb2", display={"label_35": "2400"}))

    rows = []
    for case in cases:
        suite.add(case)
        cap = case.capture
        suite.add(replace(case, name=case.name + "/amd-1002", capture=dict(cap, pci_vendor=0x1002)))
        for variant, board, product, vendor in (
            ("other-named", "trx50", BOARDS["trx50"], 0x1022), ("fallback", "tr5", LOWER, 0x1022),
            ("wrong-identity", "wrx90e", BOARDS["trx50"], 0x1022),
            ("suffix", "wrx90e", BOARDS["wrx90e"] + " Rev 1", 0x1022),
            ("case", "wrx90e", "Pro WS wrx90e-SAGE SE", 0x1022),
            ("other-vendor", "wrx90e", BOARDS["wrx90e"], 0x8086)):
            suite.rejected(case.name + "/" + variant, dict(cap, board=board, dmi_product=product, pci_vendor=vendor))
        if "firmware" in cap["inputs"]:
            suite.rejected(case.name + "/different-image",
                           dict(cap, inputs=dict(cap["inputs"], firmware="different capture image")))
            missing = deepcopy(cap)
            del missing["inputs"]["firmware"]
            suite.rejected(case.name + "/missing-image", missing)
        rows.append(dict(case=case.name, action=cap["action"], expected=case.display))
    return rows


def invalid_captures(suite):
    for board in BOARDS:
        named = suite.cases[f"named/{board}/0/pe-16"].capture
        pub = suite.cases[f"publisher/{board}/0/16"].capture
        for cap in (named, pub):
            key = f"invalid/{board}/" + cap["action"]
            suite.rejected(key + "/linux", dict(cap, inputs=dict(cap["inputs"], original_os="linux")))
            suite.rejected(key + "/fallback", dict(cap, board="tr5", dmi_product=LOWER))
        suite.rejected(f"invalid/{board}/cross-window-editor", named, {"lineEdit_15": "5"})
        suite.rejected(f"invalid/{board}/read-only-editor", pub, {"lineEdit_13": "3"})
        suite.rejected(f"invalid/{board}/extra-publisher-event",
                       dict(pub, inputs=dict(pub["inputs"], completed_events=17)))
        missing = deepcopy(pub)
        del missing["inputs"]["enable"]
        suite.rejected(f"invalid/{board}/missing-enable", missing)


def probe_batch(probe, cases):
    binary = str(probe.resolve())
    data = "".join(case.line() + "\n" for case in cases).encode()
    process = subprocess.run([binary], input=data, stdout=subprocess.PIPE, check=True, timeout=90)
    results = [json.loads(line) for line in process.stdout.splitlines()]
    equal(len(results), len(cases), "probe reply count")
    return results


def public_run(suite, probe, order):
    cases = list(suite.cases.values())
    results = probe_batch(probe, cases)
    checks = 0
    groups, reference = {}, {}
    accepted = 0
    for case, result in zip(cases, results, strict=True):
        checks += case.verify(result)
        accepted += int(case.panel is not None)
        group = case.name.split("/", 1)[0]
        group_counts = groups.setdefault(group, {"accepted": 0, "rejected": 0})
        group_counts["accepted" if case.panel is not None else "rejected"] += 1
        reference[case.name] = result

    # Compare all public publisher fields, including the raw arguments, captions
    # and visibility; both endpoints have already matched the actual PE view.
    common = set(order) | {"published_labels", "enable_read_returned", "checkbox_setter_returned", "first_refresh"}
    for acquisition, publication in suite.pairs:
        def shared(name):
            r = reference[name]
            return [(row, label) for row, label in zip(r["fields"], r["labels"], strict=True) if row[0] in common]
        left = shared(acquisition)
        equal(left, shared(publication), acquisition + " vs " + publication)
        equal(len(left), len(common), acquisition + " public shared fields")

    # Each reference below also runs in a new process. Mix two boards' pending
    # and completed histories with edits, fallback, 1405 and rejected captures.
    anchors = [
        "named/wrx90e/0/pe-16", "named/trx50/0/pe-0", "fallback/elf/0",
        "firmware/service", "publisher/trx50/2/14", "route/elf/mixed-device-vendor",
        "publisher/wrx90e/1/15", "edit/trx50/last-rail", "fallback/pe/1",
        "firmware/startup/suffix", "named/trx50/2/elf", "edit/wrx90e/last-rail",
        "firmware/apply-windows", "invalid/trx50/missing-enable", "route/pe/mixed-device-vendor",
        "named/wrx90e/2/pe-8", "publisher/trx50/0/16", "firmware/legacy-timer/other-named",
        "named/wrx90e/1/elf", "firmware/unprofiled/trx50", "invalid/wrx90e/cross-window-editor",
    ]
    fresh = {}
    extra = Counter()
    for name in anchors:
        case = suite.cases[name]
        fresh[name], = probe_batch(probe, [case])
        equal(fresh[name], reference[name], name + " standalone reference")
        extra["accepted" if case.panel is not None else "rejected"] += 1
    sequences = [anchors, list(reversed(anchors)), anchors[8:] + anchors[:8]]
    mixed = [name for sequence in sequences for name in sequence]
    actual = probe_batch(probe, [suite.cases[name] for name in mixed])
    for name, result in zip(mixed, actual, strict=True):
        equal(result, fresh[name], name + " sequential alternation")
        extra["accepted" if suite.cases[name].panel is not None else "rejected"] += 1
    return {
        "counts": dict(public_captures=len(cases) + sum(extra.values()), public_accepted=accepted + extra["accepted"],
                       public_rejected=len(cases) - accepted + extra["rejected"], public_field_observations=checks,
                       distinct_case_names=len(cases), distinct_probe_inputs=len({c.line() for c in cases}),
                       base_accepted=accepted, base_rejected=len(cases) - accepted,
                       fresh_process_reference_calls=len(fresh), mixed_sequence_calls=len(mixed),
                       full_result_comparisons=len(fresh) + len(mixed), public_probe_processes=2 + len(fresh),
                       public_common_publisher_pairs=len(suite.pairs), fields_per_common_publisher_pair=len(common)),
        "base_case_groups": groups,
        "source_paired_shared_fields": sorted(common),
        "alternation": dict(anchors=anchors, sequence_lengths=list(map(len, sequences)),
                            second_sequence="reverse", third_sequence="rotate left by 8",
                            compared="entire serialized fields, captions, panel, status and public edit map"),
        "base_transcript_sha256": fingerprint([[case.name, fingerprint(case.line()), fingerprint(result)]
                                              for case, result in zip(cases, results, strict=True)]),
        "mixed_transcript_sha256": fingerprint([[name, fingerprint(result)]
                                               for name, result in zip(mixed, actual, strict=True)]),
    }


def archive_tool(archive, name, explicit):
    if explicit:
        return explicit
    cache = archive.parent / "CMakeCache.txt"
    if cache.is_file():
        m = re.search(rf"^CMAKE_{name.upper()}:FILEPATH=(.+)$", cache.read_text(encoding="utf-8"), re.MULTILINE)
        if m and Path(m[1]).is_file():
            return m[1]
    tool = shutil.which("llvm-" + name) or shutil.which(name)
    if not tool:
        raise ValueError(f"Use --{name} to select the archive build's {name} tool")
    return tool


def build(args, elf_path):
    image = T["COMMON"]["Image"]
    elf, pe = image(elf_path, T["COMMON"]["ELF_SHA"]), image(args.windows, T["COMMON"]["PE_SHA"])
    binutils = [archive_tool(args.core_library, name, getattr(args, name)) for name in ("nm", "ar", "objdump")]
    links = symbol_links(args.core_library, *binutils, args.scratch)
    suite = Suite()
    menus = menu_witnesses(suite, elf, pe)
    named, views, source = named_witnesses(suite, elf, pe)
    fallback, fallback_rows = fallback_witnesses(suite, elf, pe)
    compare_menu_actions(suite, menus, named, fallback)
    firmware = firmware_witnesses(suite, elf, pe, args.cap)
    invalid_captures(suite)
    public = public_run(suite, args.probe, source["order"])
    counts = public.pop("counts")
    counts.update(original_scenarios=sum(suite.original.values()), reused_original_scenarios=0,
                  original_scenarios_by_operation=dict(sorted(suite.original.items())),
                  named_native_callbacks=dict(sorted(suite.events.items())), normal_type2_profiles=len(PROFILES),
                  original_invalid_inputs=0, hardware_transactions=0)
    equal(counts["public_captures"], counts["public_accepted"] + counts["public_rejected"], "public totals")
    return {
        "schema": "octool.r7.boundary-wrx90-trx50.v1", "platforms": ["WRX90E", "TRX50"],
        "baseline": "ef0846966ca380b03d87546c1da618b506dde429", "counts": counts,
        "sources": {"elf_sha256": T["COMMON"]["ELF_SHA"], "pe_sha256": T["COMMON"]["PE_SHA"],
                    "wrx90e_1405_capsule_sha256": A["R4"]["CAP_SHA"], "mbec_sha256": A["R4"]["MBEC_SHA"],
                    "menu_slot_rva": {"elf": "0x8ee5f0", "pe": "0xbdc3f0"},
                    "fallback_refresh_rva": {"elf": "0x9c63d0", "pe": "0xce1390"},
                    "firmware_CODE": {"checked_startup": "0x2030", "timer0": "0x800b",
                                      "slot_service": "0x2033", "legacy_timer": "0xd01d"},
                    "named_publication": source},
        "menu": menus, "named_window_sessions": views, "fallback_refreshes": fallback_rows,
        "firmware_cases": firmware, "registered_archive_symbols": links, "public": public,
        "method": [
            "Original menu attachment, Type 2 getters, admission, constructor visibility and each reachable AMD "
            "board slot run on pinned original instructions with ordinary complete inputs. Each routine is counted "
            "once per invocation. An admitted Intel system exercises a normally hidden AMD action without invoking it.",
            "Each named board keeps its own ELF and PE window across three refreshes. The original Qt callback "
            "snapshots supply the sixteen publication events and all seventeen prefix states. PE uses a gated cache. "
            "ELF uses fresh acquisition through its existing full-refresh action. The explicit PE publication "
            "and the whole PE refresh both run through the registered public decoder on each board.",
            "The full AMD fallback refresh receives complete readbacks and returns from its original Qt slot. "
            "The firmware comparisons use the fixed WRX90E 1405 capsule, normal host operands, and completed "
            "MCU service paths. The legacy no-request, no-service case checks preservation of supplied input.",
            "An original scenario here is a freshly executed routine or bounded session. A firmware Apply runs "
            "one host-packing session and one MCU session. Stored output scenarios are never counted. Callback "
            "snapshots, source anchors, cross-board reuse, model refusals and public field checks have separate counts.",
        ],
        "limits": [
            "Synthetic complete SMBIOS strings and captured bus observations drive original code. SKU suffixes "
            "and both-token strings test literal selection and do not establish a shipped board identity. The "
            "shared native constructor exposes one window type. The public envelope assigns a both-token string to WRX90E.",
            "The x86-64 archive ledger checks strong definitions (T), external references (U) and disassembled "
            "direct call/jump relocations from both action objects to the same publisher. The public "
            "comparison additionally covers a same-index editor override on each board and the actual dual-board "
            "publisher outputs. Full-result comparisons cover the fields exported by the named probe.",
            "No TRX50 firmware image, live device, driver, hardware write, physical rail mapping, paint timing or "
            "cross-board physical applicability was observed. Missing, mismatched and otherwise invalid inputs "
            "are tested solely on the public application model.",
        ],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--probe", required=True, type=Path)
    parser.add_argument("--core-library", required=True, type=Path)
    parser.add_argument("--nm", help="llvm-nm or GNU nm; by default use the CMake cache or PATH")
    parser.add_argument("--ar", help="llvm-ar or GNU ar from the same toolchain")
    parser.add_argument("--objdump", help="llvm-objdump or GNU objdump from the same toolchain")
    tmp = Path(os.environ.get("TMPDIR", ROOT / ".tmp-codex")).resolve()
    parser.add_argument("--scratch", type=Path, default=tmp if tmp.is_relative_to(ROOT) else ROOT / ".tmp-codex",
                        help="parent directory for two temporary archive members")
    parser.add_argument("--elf", type=Path, help="extracted fixed Linux executable instead of the ZIP member")
    parser.add_argument("--linux-zip", type=Path, default=ROOT / "dist/octool-linux.zip")
    parser.add_argument("--windows", type=Path, default=A["DEFAULT_PE"])
    parser.add_argument("--cap", type=Path, default=A["DEFAULT_CAP"])
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    if args.elf:
        report = build(args, args.elf)
    else:
        with ZipFile(args.linux_zip) as archive:
            report = build(args, ZipPath(archive, "octool-linux/octool"))
    encoded = (json.dumps(report, ensure_ascii=False, indent=2, sort_keys=True) + "\n").encode("utf-8")
    if args.output:
        args.output.write_bytes(encoded)
    elif args.check.read_bytes() != encoded:
        raise SystemExit(f"{args.check}: byte mismatch, expected SHA-256 {digest(encoded)}")
    counts = report["counts"]
    print(f"{counts['original_scenarios']} original sessions, {counts['public_captures']} public captures, "
          f"{counts['public_rejected']} expected rejections, SHA-256 {digest(encoded)}")


if __name__ == "__main__":
    main()

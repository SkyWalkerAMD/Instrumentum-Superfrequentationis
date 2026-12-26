#!/usr/bin/env python3
"""Check W790/W890 routing and independent device state against the original Linux ELF."""
import argparse
import copy
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import subprocess


HERE = Path(__file__).resolve().parent
FIXTURES = HERE.parent / "fixtures"
FILES = ("board-w790-faon-ehv-ocp-apply", "board-w790-rails-apply",
         "board-w890-vrm-mc-refresh", "board-w890-vrm-address-probe")
PANELS = ("w790_mb", "w790_mb", "w890_vrm_module", "w890_mb")


def load(name):
    return json.loads((FIXTURES / (name + ".json")).read_bytes())


def require(condition, context):
    if not condition:
        raise ValueError(context)


class Probe:
    def __init__(self, process):
        self.process = process
        self.counts = {}

    def run(self, group, capture, panel):
        # A fresh decoded capture on the same process must not inherit the previous
        # panel, edits, controller remap or partially decoded field list.
        self.process.stdin.write(json.dumps(capture) + "\n")
        self.process.stdin.flush()
        header = self.process.stdout.readline().rstrip("\r\n").split("\t")
        require(len(header) == 4, ("probe protocol", header))
        error, actual, edits, count = header
        fields = [self.process.stdout.readline().rstrip("\r\n").split("\t") for _ in range(int(count))]
        require(all(len(f) == 4 for f in fields), ("malformed field", fields))
        if panel is None:
            require(int(error) != 0 and not fields and int(edits) == 0, (group, capture, header, fields))
        else:
            require(error == "0" and actual == panel and fields, (group, capture, header, fields))
        self.counts[group] = self.counts.get(group, 0) + 1
        return fields


def menu_matrix(read, native):
    menu = runpy.run_path(str(HERE / "emulate-legacy-menu-routing.py"))
    fixture = menu["load_fixture"]()
    for function in fixture["functions"]:
        require(read(function["address"], function["size"]) == bytes.fromhex(function["code_hex"]),
                function["symbol"])
    rows = []
    vendors = (0x8086, 0x1af4, 0xffff, 0x1022, 0x1002)
    products = ("Pro WS W790E-SAGE SE", "Pro WS W890E-SAGE SE", "WRX90E / TRX50", "")
    for vendor, gnr, dmi in itertools.product(vendors, (False, True), products):
        machine = menu["MenuMachine"](fixture, {"vendor": vendor, "gnr": gnr, "board": dmi})
        result = machine.run(menu["W790"])
        windows = [w["panel"] for w in machine.panels]
        wanted = ["w890_mb", "w890_vrm_module"] if gnr else ["w790_mb", "w790_vrm_module"]
        rejected = vendor in (0x1022, 0x1002)
        require(result["outcome"] == "returned" and not result["searches"] and
                windows == ([] if rejected else wanted) and
                ("Not Supported!" in result["qt_texts"]) == rejected, (vendor, gnr, dmi, result))
        for file, panel in zip(FILES, PANELS):
            c = load(file)
            c.update(pci_vendor=vendor, gnr_sp=gnr)
            if dmi:
                c["dmi_product"] = dmi
            native.run("menu_and_capture", c, panel if panel in windows else None)
        rows.append({"vendor": hex(vendor), "gnr_sp": gnr, "dmi": dmi, "windows": windows,
                     "constructor_calls": [hex(w["call_site"]) for w in machine.panels]})
    return rows


def panel_sequence(elf, read, native):
    ocp = runpy.run_path(str(HERE / "replay-r4-w790-faon-ehv-ocp.py"))
    rails = runpy.run_path(str(HERE / "replay-r4-w790-rail-apply.py"))
    probe_b = runpy.run_path(str(HERE / "replay-r4-w890-address-probe.py"))
    mc = runpy.run_path(str(HERE / "replay-r4-w890-78f.py"))
    image = rails["Image"](elf, rails["legacy"]["ELF_SHA"])
    qt = runpy.run_path(str(HERE / "replay-tr5-qt-loadline-input.py"))["OriginalQt"](elf)
    qt_numbers = mc["w890"].qt_module.QtGeneralNumber(elf)
    probe_text = probe_b["w890"].instruction_fixture(read, probe_b["SPANS"])
    mc_text = mc["w890"].instruction_fixture(read, mc["SPANS"])
    scenarios = []
    for number, seed in enumerate((0x00, 0x1f, 0x20, 0x22, 0x46, 0x80, 0xbc, 0xff)):
        c = load(FILES[3])
        c["inputs"]["transactions"][-1]["value"] = seed
        original_probe = probe_b["Panel"](probe_text, read, seed)
        result = original_probe.run("motherboard_construct_targets", instruction_limit=30000)
        addresses = original_probe.addresses()
        require(result["outcome"] == "motherboard-refresh-entry" and original_probe.target == 0xb4, (seed, result))
        f = native.run("interleaved_panel_state", c, "w890_mb")
        require([int(row[2], 16) for row in f[1:5]] == addresses and
                [row[0] for row in f if row[3] == "0"] == [row[0] for row in original_probe.hidden],
                (seed, f, addresses, original_probe.hidden))

        # Send the same discriminating byte through the word, EC byte and MC
        # vector formats. The controller object and register route determine its meaning.
        oc = load(FILES[0])
        oc["action"] = "faon-ehv-ocp-refresh"
        del oc["inputs"]["edits"]
        device = oc["inputs"]["device"]
        words = [0xa000 | seed, 0xcf00 | (seed ^ 255)]
        device["page_words"] = words
        original_ocp = ocp["OcpPanel"](image, qt, words)
        original_ocp.invoke(0)
        displayed = original_ocp.display()
        f = native.run("interleaved_panel_state", oc, "w790_mb")
        require([int(row[2]) for row in f] == displayed and [r[0] for r in f] == ["label_46", "label_47"],
                (seed, f, displayed))

        rc = load(FILES[1])
        bank = rails["Rails"]([False, True, False])
        bank.bytes = [seed, seed ^ 255, 0x80]
        rdev = rc["inputs"]["device"]
        for op, byte in zip(rdev["reads"], bank.bytes):
            op["value"] = byte
        rdev["accepts_writes"] = list(bank.accepts)
        edits = [str(820 + seed), str(1050 + seed), str(1020 - seed)]
        rc["inputs"]["edits"] = dict(zip(("lineEdit_6", "lineEdit_7", "lineEdit_8"), edits))
        original_rails = rails["LinuxPanel"](image, qt, edits, bank).execute()
        f = native.run("interleaved_panel_state", rc, "w790_mb")
        require([int(row[2]) for row in f[-3:]] == original_rails and
                [row[0] for row in f[-3:]] == ["label_13", "label_14", "label_16"], (seed, f, original_rails))
        require(["information", "Write", "Applied!"] in bank.events and
                any(row[0] == "pushButton" and row[2] == "Applied!" for row in f),
                ("rail Apply after refused writes", seed))

        c = load(FILES[2])
        values = c["inputs"]["gamer_values"]
        values[0][4:6] = [seed, 0xed]
        values[1][4:6] = [0x12, seed ^ 255]
        original_mc = mc["Panel"](mc_text, read, qt_numbers, rows=values)
        require(original_mc.run("refresh", instruction_limit=65536)["outcome"] == "mc-refreshed", seed)
        f = native.run("interleaved_panel_state", c, "w890_vrm_module")
        actual = [row[1] if row[0].startswith("comboBox") else row[2] for row in f]
        want = [str(write[2]) for write in original_mc.mc_writes]
        require(actual == want and len(want) == 14, (seed, actual, want))

        # Re-enter the VRM dialog with a real 24-operation replay after the motherboard
        # selected its own A4/A8 or B0/B4 route. Its MC controller still addresses AC.
        ec = load("board-w890-vrm-mc-ec-refresh")
        trace = ec["inputs"]["ec_trace"]
        bus = trace["transactions"]
        require({op["address"] for op in bus if "address" in op} == {0xac}, "MC controller source")
        bus[2]["value"], bus[13]["value"] = seed, seed ^ 255
        original_ec = mc["Panel"](mc_text, read, qt_numbers, trace=trace)
        require(original_ec.run("refresh", instruction_limit=65536)["outcome"] == "mc-refreshed" and
                original_ec.count == len(bus) == 24, "complete MC EC sequence")
        fields = native.run("independent_mc_ec", ec, "w890_vrm_module")
        displayed_ec = [row[1] if row[0].startswith("comboBox") else row[2] for row in fields]
        require(displayed_ec == [str(entry[2]) for entry in original_ec.mc_writes], (seed, fields))
        cut = [i for i, op in enumerate(bus) if op["op"] == "read-block"][number]
        trace["transactions"] = bus[:cut + 1]
        length = number % 4
        bus[cut]["bytes"] = bus[cut]["bytes"][:length]
        short = mc["Panel"](mc_text, read, qt_numbers, trace=trace)
        require(short.run("refresh", instruction_limit=65536)["outcome"] == "vector-range-error" and
                short.count == cut + 1 and short.range_error == {"missing_index": 3, "vector_size": length} and
                not short.mc_writes, (cut, short.range_error))
        native.run("independent_mc_ec", ec, None)
        # The failed MC capture must not suppress the next independently loaded W790 refresh.
        after = native.run("independent_mc_ec", oc, "w790_mb")
        require([int(row[2]) for row in after] == displayed, (seed, after, displayed))
        scenarios.append({"shared_byte": hex(seed), "w890_mb_addresses": [hex(a) for a in addresses],
                          "w790_ocp_labels": displayed, "w790_rail_labels": original_rails,
                          "w890_mc_dvid_nibbles": [actual[2], actual[3], actual[9], actual[10]],
                          "independent_mc_ec_address": "0xac", "short_block_transaction": cut,
                          "supplied_bytes": length, "mc_setters_on_short": len(short.mc_writes)})
    return scenarios


def negative_controls(native):
    for i, file in enumerate(FILES):
        c = load(file)
        for other in FILES:
            if other == file:
                continue
            alternative = load(other)
            # The board, selected action, and transport payload must all agree.
            native.run("transport_exchange", dict(c, inputs=alternative["inputs"]), None)
            if c["board"] != alternative["board"]:
                native.run("route_exchange", dict(c, board=alternative["board"], gnr_sp=alternative["gnr_sp"]), None)
        for key in ("gnr_sp", "pci_vendor", "action", "board", "inputs"):
            invalid = copy.deepcopy(c)
            del invalid[key]
            native.run("missing_and_malformed_route", invalid, None)
        for key, value in (("gnr_sp", 1), ("gnr_sp", "false"), ("pci_vendor", -1), ("pci_vendor", 0x10000)):
            native.run("missing_and_malformed_route", dict(c, **{key: value}), None)
        native.run("valid_after_rejections", c, PANELS[i])
    for addr in (0xbc, 0xbe, 0xb0, 0xb4, 0xa4, 0xa8, 0x22):
        c = load("board-w890-vrm-mc-ec-refresh")
        for op in c["inputs"]["ec_trace"]["transactions"]:
            if "address" in op:
                op["address"] = addr
        native.run("wrong_controller_or_selector", c, None)
    for selector in (0x78c, 0x78d, 0x78e, 0xbc, 0xb4):
        c = load(FILES[2])
        c["inputs"]["selector"] = selector
        native.run("wrong_controller_or_selector", c, None)
    for address, command in ((0xbe, 0x46), (0xac, 0x46), (0xb0, 0x46), (0xbc, 0x28), (0x22, 1)):
        c = load(FILES[0])
        c["inputs"]["device"].update(address=address, command=command)
        native.run("wrong_controller_or_selector", c, None)
    for reg in (0xa4, 0xa8, 0xac, 0xbc, 0xb0):
        c = load(FILES[3])
        c["inputs"]["transactions"][1]["value"] = reg
        native.run("wrong_controller_or_selector", c, None)
    for file, other in (("w790-rails-refresh", "board-w890-rails-refresh"),
                        ("board-w890-rails-refresh", "w790-rails-refresh")):
        c = load(file)
        native.run("common_rails_refresh", c, c["board"] + "_mb")
        native.run("common_rails_refresh", dict(c, inputs=load(other)["inputs"]), None)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--probe", type=Path, required=True, help="compiled r4-workstation-boundary-probe.cpp")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    args = parser.parse_args()
    reader = runpy.run_path(str(HERE / "replay-board-w890.py"))
    read = reader["elf_reader"](args.elf)
    with subprocess.Popen([str(args.probe.resolve())], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          encoding="utf-8") as process:
        native = Probe(process)
        try:
            menus = menu_matrix(read, native)
            scenarios = panel_sequence(args.elf, read, native)
            negative_controls(native)
        finally:
            process.stdin.close()
        require(process.wait() == 0, "native probe exit")
    spans = {"original_menu": (0x8f0120, 671), "w790_ocp": (0x3b86c0, 0x45),
             "w790_rails_apply": (0xa2d180, 0x8f2), "w890_constructor": (0xa3ea90, 0x26d),
             "w890_vrm_refresh": (0xa479d0, 0x121b)}
    report = {
        "scope": "Original Linux OCTool 1.5.06 instructions with mocked Qt, PCI and device operations. "
                 "Every native assertion uses decodeBoardPanelCapture in one process.",
        "source_elf_sha256": reader["base"].SOURCE_SHA, "hardware_accessed": False,
        "reproduce": {"build_probe": "c++ -std=c++11 -Igui/core analysis/tools/r4-workstation-boundary-probe.cpp "
                                    "PATH_TO_LIBOCTOOL_CORE_A -o BOARD_PROBE",
                      "run": "python -B analysis/tools/replay-r4-workstation-boundary.py --elf ORIGINAL_ELF "
                             "--probe BOARD_PROBE --check docs/validation/r4-boundary-w790-w890.json"},
        "spans": {name: {"elf_rva": hex(start), "length": size, "sha256": hashlib.sha256(read(start, size)).hexdigest()}
                  for name, (start, size) in spans.items()},
        "counts": {"original_menu": len(menus), "original_panel_bodies": 6 * len(scenarios),
                   "native_capture_by_group": native.counts, "native_total": sum(native.counts.values())},
        "menu": menus, "interleaved_panels": scenarios,
        "legacy_quirk": ["w890_b4_probe_also_routes_b0", "w790_rail_applied_after_refusal"],
        "limits": "The W890 motherboard constructor stops at the next refresh call. The independent MC dialog "
                  "runs with injected return vectors and separately with 24 simulated EC operations. Input rejection means unusable capture, "
                  "not a reported original hardware failure.",
        "r5": "Follow the four actual OCP reads in w890_mb::refresh for both B4-status branches. "
              "Use distinct B0 and B4 word replies to distinguish them from the independent VRM dialog.",
    }
    raw = (json.dumps(report, indent=2) + "\n").encode("utf-8")
    if args.check:
        require(json.loads(args.check.read_bytes()) == report, "recorded workstation boundary differs")
    if args.output:
        args.output.write_bytes(raw)
    print(json.dumps(report["counts"]))


if __name__ == "__main__":
    main()

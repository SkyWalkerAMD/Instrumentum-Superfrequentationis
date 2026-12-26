#!/usr/bin/env python3
"""Replay W790/W890 original windows and check interleaved public panel decodes and edits."""

import argparse
from collections import Counter
from copy import deepcopy
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
REPORTS = ROOT / "docs/validation"
FIXTURES = ROOT / "analysis/fixtures"
PANELS = {
    "r6-w790-vrm-loadline-apply": "w790_vrm_module",
    "r6-w790-mc-vccd-apply": "w790_mb",
    "r6-w890-vcore2-refresh": "w890_mb",
    "r6-w890-rail-apply": "w890_vrm_module",
}
RAILS = ("vcore", "fivra", "faon", "ehv")


def equal(actual, expected, context):
    if actual != expected:
        raise ValueError(f"{context}: {actual!r} != {expected!r}")


def fingerprint(value):
    return hashlib.sha256(json.dumps(value, ensure_ascii=True, separators=(",", ":"),
                                     sort_keys=True).encode()).hexdigest()


def load_file(name):
    return json.loads((FIXTURES / (name + ".json")).read_bytes())


def fields(result):
    return {control: (raw, display) for control, raw, display, visible in result["fields"]}


class Probe:
    def __init__(self, process):
        self.process = process
        self.calls = Counter()
        self.rejected = 0

    def run(self, group, capture, panel, edits=None):
        request = json.dumps(capture, ensure_ascii=True)
        if edits is not None:
            request += "\t" + json.dumps(edits, ensure_ascii=True)
        self.process.stdin.write(request + "\n")
        self.process.stdin.flush()
        answer = json.loads(self.process.stdout.readline())
        self.calls[group] += 1
        if panel is None:
            equal((answer["error"] != 0, answer["fields"], answer["edits"]), (True, [], {}), group)
            self.rejected += 1
        else:
            equal((answer["error"], answer["panel"], bool(answer["fields"])), (0, panel, True), group)
        return answer


class Originals:
    def __init__(self, elf_path, pe_path):
        def program(filename):
            return runpy.run_path(str(HERE / filename))
        self.previous = program("check-r5-workstation-boundaries.py")
        self.wa = program("replay-r6-w790-a.py")
        self.wb = program("replay-r6-w790-b.py")
        self.ga = program("replay-r6-w890-a.py")
        self.gb = program("replay-r6-w890-b.py")
        self.products = {key: program("check-r6-" + script + ".py") for key, script in
                         (("wa", "w790-dialog"), ("wb", "w790-mc-vccd"),
                          ("ga", "w890-vcore2"), ("gb", "w890-rail-apply"))}
        self.panel = json.loads((REPORTS / "r6-w790-a-rea.json").read_bytes())["panel"]
        image = self.wa["COMMON"]
        self.elf = image["Image"](elf_path, image["ELF_SHA"])
        self.pe = image["Image"](pe_path, image["PE_SHA"])
        self.uint = self.wb["OriginalQt"](elf_path)
        qt = self.wa["TIMING"]["QtDouble"](elf_path)
        self.formatter = self.wa["TIMING"]["NUMBER"]["QtGeneralNumber"](elf_path)
        # Our two-platform corpus contains finite decimal values (including -1). The PE and ELF
        # Qt exports for these values are also exercised by the independent per-track replay.
        self.dialogs = [self.wa["Dialog"](src, windows, qt, qt.convert, self.formatter)
                        for windows, src in enumerate((self.elf, self.pe))]
        api = self.gb["w890"]
        self.read = api.elf_reader(elf_path)
        self.ga_code = api.instruction_fixture(self.read, self.ga["FUNCTIONS"])
        self.ga_bind = api.instruction_fixture(self.read, self.ga["probe"]["SPANS"])
        self.gb_code = api.instruction_fixture(self.read, self.gb["SPANS"])
        gb_bind = api.instruction_fixture(self.read, self.gb["BIND"])
        self.gb_images = self.gb["controller_images"](gb_bind, self.read, 0xf8)
        self.gb_pe = self.gb["pe_controller_images"](self.pe, 0xf8)
        self.numbers = self.gb["r5"]["Numbers"](elf_path)
        self.ga_images = {}
        self.calls = Counter(elf_w890_dialog_constructor=1, pe_w890_dialog_constructor=1)

    def w790_dialog(self, probe, group, case, windows, override=False):
        original = self.dialogs[windows].run(case)
        self.calls[("elf", "pe")[windows] + "_w790_dialog"] += 1
        adapter = self.products["wa"]
        given = adapter["capture"](case, ("linux-1506", "windows-1506")[windows], self.panel["controls"])
        captured = deepcopy(given)
        edits = None
        if override:
            idx = case["row"]
            name = self.panel["controls"][idx][2]["name"]
            captured["inputs"]["rows"][idx][2] = "3.125"
            edits = {name: case["loadline"]}
        result = probe.run(group, captured, "w790_vrm_module", edits)
        adapter["compare"]({"input": case, "observation": original}, given, fields(result), self.panel)
        return original, result

    def w790_board(self, probe, case, windows):
        source = ("linux", "windows")[windows]
        original = self.wb["run_case"](self.elf, self.pe, self.uint, windows, case, True)
        self.calls[("elf", "pe")[windows] + "_w790_motherboard"] += 1
        given = self.products["wb"]["capture"](case, source)
        edited = deepcopy(given)
        edited["inputs"]["edits"]["lineEdit_5"] = "1200"
        observed = probe.run("same_lineEdit5", edited, "w790_mb", {"lineEdit_5": case["edit"]})
        self.products["wb"]["compare_panel"](fields(observed), original, "MC_VCCD " + source)
        return original

    def w890_board(self, probe, case):
        key = (case["probe_status"], tuple(case["vout_modes"]))
        if key not in self.ga_images:
            self.ga_images[key] = self.ga["construct"](self.ga_bind, self.read, *key)
            self.calls["elf_w890_motherboard_constructor"] += 1
        images, metadata = self.ga_images[key]
        m = self.ga["Refresh"](self.ga_code, self.read, images, case)
        outcome = m.run("w890_mb::refresh", instruction_limit=40000)["outcome"]
        self.calls["elf_w890_motherboard"] += 1
        original = self.ga["verify"](m, case, outcome)
        capture = self.products["ga"]["captured"](case)
        actual = probe.run("same_cd_bytes", capture, "w890_mb")
        self.products["ga"]["compare"]({"input": case, "observed": original},
                                       [row[:3] for row in actual["fields"]], metadata)
        return original

    def w890_dialog(self, probe, group, rail, edits, combos, refused=(), short=None, override_index=2, device=None):
        origin = self.gb
        page, read_address = origin["RAILS"][rail][5:7]
        write_address = 0xa0 if rail == "vcore" else 0x80
        dev = device if device is not None else origin["new_device"](1 - page)
        ids = {("word", 0x2b): "vmin", ("word", 0x24): "vmax", ("block", 7): "loadline",
               ("block", 1): "iout", ("block", 2): "temp", ("block", 5): "dvid"}

        def state():
            return sorted([[address, p, ids[kind, cmd], word]
                           for (address, p, kind, cmd), word in dev["data"].items()])

        source = dict(rail=rail, edits=list(edits), combos=list(combos), mode_reply_at_80=0xf8,
                      initial_write_page=dev["pages"][write_address], refused_apply_transfers=list(refused))
        if short is not None:
            source["short_block"] = list(short)
        given = self.products["gb"]["capture"](source, state())
        trace = given["inputs"]["refresh_trace"]
        # The headers are opaque. Supply distinct load-line payloads to A0, A4, A8, and AC.
        # This would expose the W790 copied-row bug if it leaked into W890's own window.
        for event in trace:
            if event["op"] == "read-block" and len(event["bytes"]) >= 4:
                event["bytes"][2] = (event["bytes"][2] + event["address"]) & 255
        m = origin["Rail"](self.gb_code, self.read, self.numbers, self.formatter, self.gb_images,
                           rail, edits, combos, trace, dev, set(refused))
        outcome = m.run(rail, instruction_limit=100000)["outcome"]
        self.calls["elf_w890_dialog"] += 1
        requests = origin["pe_replay"](self.pe, rail, edits, combos, self.gb_pe, self.numbers)
        self.calls["pe_w890_dialog_to_refresh"] += 1
        equal(requests, [r[:4] for r in m.requests], "PE/ELF rail requests")
        equal(m.notice, ["Write", "Applied!"], "standalone rail modal")
        equal({r[1] for r in m.requests if r[0] != "gate"}, {write_address}, "actual rail destination")
        name = self.products["gb"]["control"](rail, override_index)
        edited = deepcopy(given)
        edited["inputs"]["edits"][name] = "37"
        actual = probe.run(group, edited, "w890_vrm_module", {name: edits[override_index]})
        public = fields(actual)
        equal((int(public["rail_write_address"][0]), int(public["rail_read_address"][0])),
              (write_address, read_address), "base and derived addresses")
        equal((public["rail_constructor_modes"][0], public["rail_vcore_read_exponent"][0]),
              ("248,248,248,248", "-8"), "four independent original constructor replies")
        ordered = self.products["gb"]["ordered_writes"](public["rail_apply_trace"][0])
        equal(ordered, m.requests, "all original ordered rail writes")
        equal(sorted(self.products["gb"]["registers"](public["rail_registers"][0])), state(), "shared device image")
        equal((public["rail_outcome"][0], int(public["rail_published"][0])),
              (outcome, len(m.published)), "W890 setter publication")
        published = [(n, display if n.startswith("lineEdit") else raw)
                     for (n, raw, display, _), label in zip(actual["fields"], actual["labels"], strict=True)
                     if n.startswith(("lineEdit", "comboBox")) and label != "Retained control"]
        equal(published, [(self.products["gb"]["control"](r, i), str(v)) for r, i, v in m.published],
              "original W890 setter targets and values")
        return dict(write=write_address, page=page, read=read_address, published=len(m.published), outcome=outcome,
                    requests=len(m.requests), request_sha256=fingerprint(m.requests))


def menu_routes(src, probe):
    data = src.previous["MENU"]["load_fixture"]()
    for f in data["functions"]:
        equal(src.elf.read(f["address"], f["size"]), bytes.fromhex(f["code_hex"]), "menu original")
    rows = []
    for vendor, gnr, dmi in itertools.product((0x8086, 0x1002, 0x1022, 0xffff), (False, True),
                                               ("W790 / W890E / WRX90E", "unmatched")):
        m = src.previous["MENU"]["MenuMachine"](data, dict(vendor=vendor, gnr=gnr, board=dmi))
        outcome = m.run(src.previous["MENU"]["W790"])
        equal((outcome["outcome"], outcome["searches"]), ("returned", []), "ELF workstation route")
        elf = [f["panel"] for f in m.panels]
        pe, _ = src.previous["windows_routes"](src.pe, vendor, int(gnr))
        src.calls.update(("elf_menu", "pe_menu"))
        equal(pe, elf + (["GNR Tuners"] if gnr and elf else []), "OS menu difference")
        for file, panel in PANELS.items():
            capture = dict(load_file(file), pci_vendor=vendor, gnr_sp=gnr, dmi_product=dmi)
            probe.run("menu", capture, panel if panel in elf else None)
        rows.append(dict(vendor=hex(vendor), gnr=gnr, dmi=dmi, elf=elf, pe=pe))
    return rows


def rail_matrix(src, probe):
    rows = []
    for row, rail in enumerate(RAILS):
        for ll, fault in itertools.product(("1.25", "-1"), ("complete", "refused", "first-short", "later-short")):
            at = {"first-short": 0, "later-short": 8}.get(fault, -1)
            w = src.wa["make_case"](f"{rail}-{ll}-{fault}", row, ll, vmin="1100", vmax="905",
                                    combos=[3, 1, 4, 2], at_reply=at, return_length=2,
                                    reject_select=[2] if fault == "refused" else [])
            original, _ = src.w790_dialog(probe, "same_rail_forms", w, 0, override=True)
            g = src.w890_dialog(probe, "same_rail_forms", rail, ("1100", "905", ll), (3, 1, 4, 2),
                                refused=[1] if fault == "refused" else (),
                                short=(at, 2) if at >= 0 else None)
            pe, _ = src.w790_dialog(probe, "reopen_previous_rail", w, 1, override=True)
            equal(pe, original, "W790 Windows/Linux after W890 window")
            qt_setters = sum(v is not None for r in pe["qt_rows"] for v in r)
            rows.append(dict(row=rail, edit=src.wa["EDITS"][row], text=ll, fault=fault,
                             w790=dict(address=(0xbe, 0xbc)[row // 2], page=row % 2,
                                       writes=original["device_raw"], qt_setters=qt_setters,
                                       events=original["event_sha256"]), w890=g))
    return rows


def cd_matrix(src, probe):
    rows = []
    for raw, length, status in itertools.product((0, 1, 0x120, 0xf123), (0, 2, 3, 4), (0x40, 0x41)):
        payload = [0x55, 0xaa, raw & 255, raw >> 8][:length]
        w = src.wa["make_case"]("cross-CD", at_reply=0, return_length=length,
                                 initial_registers={"0": {"7": raw}})
        r, _ = src.w790_dialog(probe, "same_cd_bytes", w, status & 1)
        case = src.ga["input_row"]("cross-CD", probe_status=status, first_pages=[[], payload])
        g = src.w890_board(probe, case)
        rows.append(dict(payload=payload, probe=status, w790_address=0xbe, w890_address=g["events"][0][1],
                         w790_first_row=r["qt_rows"][0][2], w890_label_9=g["published"].get("label_9"),
                         w790_outcome=r["outcome"], w890_outcome=g["outcome"]))
    return rows


def same_edit(src, probe):
    rows = []
    for text, phase in itertools.product(("1099", "1211", "1801"), ("complete", "refuse", "short")):
        case = dict(edit=text)
        if phase == "refuse":
            case["reject_write"] = list(range(9))
        if phase == "short":
            case["short_at"] = 1
        linux = src.w790_board(probe, case, 0)
        g = src.w890_dialog(probe, "same_lineEdit5", "fivra", ("", text, ""), (2, 1, 4, 13),
                            refused=(1,) if phase == "refuse" else (),
                            short=(5, 2) if phase == "short" else None, override_index=1)
        windows = src.w790_board(probe, case, 1)
        if (text, phase) == ("1801", "complete"):
            equal((linux["label_12"], windows["label_12"]), ("1810", "1800"), "original ABI input limit")
        rows.append(dict(edit="lineEdit_5", text=text, phase=phase, w790_elf=linux["label_12"],
                         w790_pe=windows["label_12"], w790_destination=0xc4, w890=g))
    return rows


def interleaved_devices(src, probe):
    rows = []
    for fault in ("complete", "truncate", "refused"):
        device = src.gb["new_device"](1)
        first = src.w890_dialog(probe, "persistent_80", "faon", ("", "905", "1.25"), (2, 1, 3, 7),
                                short=(9, 2) if fault == "truncate" else None, device=device)
        original_word = device["data"][0x80, 0, "block", 7]
        w = src.wa["make_case"]("independent-FAON", 2, "-1", reject_select=[0])
        r, before = src.w790_dialog(probe, "independent_bc", w, 0, True)
        second = src.w890_dialog(probe, "persistent_80", "ehv", ("", "905", "-1"), (3, 1, 4, 9),
                                 refused=(6,) if fault == "refused" else (), device=device)
        _, after = src.w790_dialog(probe, "independent_bc", w, 0, True)
        equal(before, after, "W790 state after independent W890 Apply")
        new_word = device["data"][0x80, 0, "block", 7]
        equal((original_word, new_word), (64, 64 if fault == "refused" else 65485),
              "EHV overwrites the same FAON 0x80/page 0 load-line word only when accepted")
        rows.append(dict(fault=fault, first=first, second=second, loadline_before=original_word,
                         loadline_after=new_word, w790_raw=r["device_raw"], w790_state=fingerprint(after)))
    return rows


def rejected_inputs(probe):
    good = {name: load_file(name) for name in PANELS}
    loops = 0
    for name, capture in good.items():
        expected = probe.run("clean_before_fault", capture, PANELS[name])
        for other, foreign in good.items():
            if name == other:
                continue
            probe.run("swapped_payload", dict(capture, inputs=foreign["inputs"]), None)
            if capture["board"] != foreign["board"]:
                probe.run("swapped_board", dict(capture, board=foreign["board"], gnr_sp=foreign["gnr_sp"]), None)
            for fixture in (foreign, capture):
                source = other if fixture is foreign else name
                reply = probe.run("recover_after_swap", fixture, PANELS[source])
                if fixture is capture:
                    equal(reply, expected, "failed prior capture did not pollute result")
            loops += 1
        if capture["action"] == "board-vcore2-refresh":
            probe.run("no_editor_on_refresh", capture, None, {"lineEdit_5": "1211"})
        else:
            probe.run("other_row_editor", capture, None, {"lineEdit_75": "1211"})
    for addr in (0x80, 0xa0, 0xa4, 0xa8, 0xac, 0xb0, 0xb4, 0xbc, 0xbe, 0xc4):
        for file in good:
            cap = deepcopy(good[file])
            data = cap["inputs"]
            if cap["action"] == "vrm-rail-apply":
                entry = next(e for e in data["refresh_trace"] if e["op"] == "read-block")
            elif cap["action"] == "mc-vccd-apply":
                entry = data["device"]
            else:
                entry = data["devices"][0]
            valid = entry["address"] == addr
            entry["address"] = addr
            probe.run("address_ownership", cap, PANELS[file] if valid else None)
    return loops


def cli_manifest(probe):
    files = tuple(PANELS) + ("r6-w790-vrm-loadline-short", "r6-w790-mc-vccd-short",
                             "r6-w890-vcore2-ac-short", "r6-w890-rail-short")
    rows = []
    for name in files:
        base = load_file(name)
        panel = next(panel for file, panel in PANELS.items()
                     if (base["board"], base["action"].split("-")[:2]) ==
                     (load_file(file)["board"], load_file(file)["action"].split("-")[:2]))
        for mode in ("normal", "wrong-selector", "edit"):
            cap = deepcopy(base)
            edits = None
            expected = panel
            if mode == "wrong-selector":
                cap["gnr_sp"] = not cap["gnr_sp"]
                expected = None
            elif mode == "edit":
                action = cap["action"]
                if action == "vrm-rail-apply":
                    edits = {next(iter(cap["inputs"]["edits"])): "905"}
                elif action == "mc-vccd-apply":
                    edits = {"lineEdit_5": "1211"}
                elif action == "vrm-loadline-apply":
                    edits = {"lineEdit_6": "-1"}
                else:
                    edits = {"lineEdit_5": "1211"}
                    expected = None
            result = probe.run("linux_cli_vectors", cap, expected, edits)
            rows.append(dict(fixture=name, fixture_sha256=hashlib.sha256((FIXTURES / (name + ".json")).read_bytes()).hexdigest(),
                             mode=mode, edits=edits, accepted=not result["error"], panel=result["panel"],
                             fields=fingerprint(result["fields"]), labels=fingerprint(result["labels"]),
                             editable=fingerprint(result["edits"])))
    return rows


def check_cli(cli, scratch, report):
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch, prefix="w-r6-") as temp:
        path = Path(temp) / "capture.json"
        for row in report["cli_cases"]:
            src = FIXTURES / (row["fixture"] + ".json")
            equal(hashlib.sha256(src.read_bytes()).hexdigest(), row["fixture_sha256"], "fixture hash")
            cap = load_file(row["fixture"])
            if row["mode"] == "wrong-selector":
                cap["gnr_sp"] = not cap["gnr_sp"]
            path.write_text(json.dumps(cap), encoding="utf-8")
            command = [str(cli.resolve()), "board-panel-decode", "--file", str(path)]
            for k, v in (row["edits"] or {}).items():
                command.extend(("--panel-edit", k + "=" + v))
            run = subprocess.run(command, capture_output=True, timeout=30)
            result = json.loads(run.stdout)
            equal((result["ok"], run.returncode == 0), (row["accepted"], row["accepted"]), row["fixture"])
            payload = result["data"]
            equal((payload["offline"], payload["hardware_accessed"], payload["panel"]),
                  (True, False, row["panel"]), "CLI route")
            ordered = [[f[k] for k in ("control", "raw", "display", "visible")] for f in payload["fields"]]
            equal((fingerprint(ordered), fingerprint([f["label"] for f in payload["fields"]]),
                   fingerprint(payload.get("panel_inputs", {}))),
                  (row["fields"], row["labels"], row["editable"]), "CLI field / edit / label content")
    print(f"{len(report['cli_cases'])} Linux CLI W790/W890 boundary captures matched.")


def source_windows(src):
    windows = {}
    for name, image, base, anchors in (
        ("elf", src.elf, 0, {"menu": 0x8f0120, "w790_dialog_fivra": 0xa375c0, "w790_board_vccd": 0xa2d449,
                             "w890_board_cd": 0x3cc254, "w890_vrm_faon": 0xa4b240, "w890_vrm_ehv": 0xa4b6a0}),
        ("windows", src.pe, 0x140000000, {"menu": 0xbe5960, "w790_vccd_unsigned_limit": 0xd5b69c,
                                         "w790_dialog_fivra": 0xd60520, "w890_vrm_faon": 0xd6c9b0,
                                         "w890_vrm_ehv": 0xd6c6c0, "w890_writer_base": 0x44fe5f})):
        windows[name] = {key: dict(rva=hex(rva), bytes=image.read(base + rva, 16).hex()) for key, rva in anchors.items()}
    return windows


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--elf", type=Path)
    p.add_argument("--windows", type=Path)
    p.add_argument("--probe", type=Path, help="r6-workstation-boundary-probe linked to the public core and cli/json.cpp")
    p.add_argument("--cli", type=Path, help="run the archive's incremental CLI vectors")
    p.add_argument("--scratch", type=Path, help="temporary capture directory for CLI mode")
    mode = p.add_mutually_exclusive_group(required=True)
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = p.parse_args()
    if args.cli:
        if not args.check or not args.scratch:
            p.error("CLI mode requires --check ARCHIVE and --scratch DIRECTORY")
        return check_cli(args.cli, args.scratch, json.loads(args.check.read_bytes()))
    if not all((args.elf, args.windows, args.probe)) or not __debug__:
        p.error("original mode requires --elf, --windows and --probe with Python assertions enabled")
    src = Originals(args.elf, args.windows)
    with subprocess.Popen([str(args.probe.resolve())], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          encoding="utf-8") as process:
        native = Probe(process)
        try:
            menu = menu_routes(src, native)
            rails = rail_matrix(src, native)
            cd = cd_matrix(src, native)
            editor = same_edit(src, native)
            sequence = interleaved_devices(src, native)
            swaps = rejected_inputs(native)
            cli = cli_manifest(native)
        finally:
            process.stdin.close()
        equal(process.wait(timeout=10), 0, "persistent public decoder exit status")
    counts = dict(original_by_group=dict(src.calls), original_total=sum(src.calls.values()),
                  native_public_by_group=dict(native.calls), native_public_total=sum(native.calls.values()),
                  native_public_rejected=native.rejected, native_public_usable=sum(native.calls.values()) - native.rejected,
                  cross_rail_triplets=len(rails), same_lineEdit5_triplets=len(editor),
                  shared_device_sequences=len(sequence), swapped_input_sequences=swaps, cli_vectors=len(cli))
    record = dict(schema="octool.r6.workstation-boundaries.v1", hardware_accessed=False,
                  source_elf_sha256=src.wa["COMMON"]["ELF_SHA"], source_pe_sha256=src.wa["COMMON"]["PE_SHA"],
                  source_windows=source_windows(src), counts=counts, menu=menu, same_rail_controls=rails,
                  identical_cd_replies=cd, lineEdit5_owners=editor, interleaved_devices=sequence, cli_cases=cli,
                  legacy_quirk=["w790_dialog_bc_rows_display_be", "w790_dialog_negative_loadline_wraps_to_u16",
                                "w790_mc_vccd_linux_signed_target_windows_clamps_1800",
                                "w890_vcore2_short_block_skips_clear_and_ec_restore",
                                "w890_faon_ehv_apply_alias_base_page_zero"],
                  new_boundary_legacy_quirks=[],
                  scope="One public process decodes and edits all captures. Mock devices return the inputs shown. "
                        "W790 button bodies and the four W890 standalone Apply slots execute on original ELF/PE "
                        "bytes; PE W890 stops at refresh entry. W890 motherboard and standalone refresh are exercised "
                        "on ELF. Finite text conversions use the pinned ELF Qt routines. CLI vectors use the same "
                        "public fields and run separately on the offline Linux binary.",
                  r7="Trace the retained W890 0x80 VOUT_MODE exponent and W790 chip exponents across two "
                     "polling cycles, including a failed second constructor and any surviving original window.")
    encoded = (json.dumps(record, indent=2) + "\n").encode("utf-8")
    if args.check:
        equal(args.check.read_bytes() == encoded, True, "archived boundary report bytes")
    if args.output:
        args.output.write_bytes(encoded)
    print(json.dumps(counts))


if __name__ == "__main__":
    main()

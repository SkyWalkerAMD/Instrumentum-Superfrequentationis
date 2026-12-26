#!/usr/bin/env python3
"""Compare a Linux OCTool CLI with recorded original-instruction results for six boards."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


REPORTS = {
    "w790": "r3-w790-bc-panel.json",
    "w890": "r3-w890-78e.json",
    "wrx90e": "r3-wrx90-tmc.json",
    "trx50": "r3-trx50-full-refresh.json",
    "z790": "r3-z790-kmod-tppd.json",
}


def check(actual, expected):
    if actual != expected:
        raise AssertionError(f"observed {actual!r}, expected {expected!r}")


class Comparison:
    def __init__(self, args, scratch):
        self.args = args
        self.scratch = scratch
        self.cases = {}
        self.current = ""

    def fixture(self, stem):
        return json.loads((self.args.fixtures / (stem + ".json")).read_bytes())

    def report_path(self, board):
        raw = self.args.reports / (board + ".json")
        if raw.is_file():
            return raw
        return self.args.x870e / "replay.json" if board == "x870e" else self.args.reports / REPORTS[board]

    def report(self, board):
        return json.loads(self.report_path(board).read_bytes())

    def invoke(self, name, command, *options, ok=True):
        self.current = name
        p = subprocess.run([self.args.cli, command, *options], capture_output=True, timeout=30)
        check(p.stderr, b"")
        data = json.loads(p.stdout)
        check((p.returncode == 0, data["ok"], data["error"] == 0), (ok, ok, ok))
        check((data["data"]["offline"], data["data"]["hardware_accessed"]), (True, False))
        self.cases[name] = {"command": command, "expected_success": ok}
        return data["data"]

    def capture(self, name, capture, command="board-panel-decode", ok=True):
        path = self.scratch / "capture.json"
        path.write_text(json.dumps(capture))
        return self.invoke(name, command, "--file", path, ok=ok)

    def w790(self):
        evidence = self.report("w790")
        for case in evidence["refresh_cases"]:
            cap = self.fixture("board-w790-faon-ehv-loadline-refresh")
            words = case["words_by_page"]
            reads = [t for t in cap["inputs"]["transactions"] if t["op"] == "read-word"]
            for read, word in zip(reads, words):
                read["value"] = int(word, 16)
            fields = self.capture("W790 read " + "/".join(words), cap)["fields"]
            check([int(f["display"]) for f in fields], case["label_44_45"])
        for case in evidence["apply_inputs"]:
            cap = self.fixture("board-w790-faon-ehv-loadline-apply")
            inp = cap["inputs"]
            inp["edits"]["lineEdit_20"], inp["edits"]["lineEdit_21"] = case["lineEdit_20_21"]
            device = inp["device"]
            device["page_words"] = [0xc880, 0xc99a]
            for key in ("accepts_faon_block", "accepts_faon_word", "accepts_ehv_word"):
                device[key] = case["mock_persists_writes"]
            fields = self.capture("W790 Apply " + case["case"], cap)["fields"]
            words = []
            for field in fields[:-3]:
                pair = re.search(r"page(\d+)\[0x28\]=(0x[0-9a-f]+)$", field["raw"])
                if pair:
                    words.append([int(pair.group(1)), pair.group(2)])
            check(words, case["requested_word_pages_and_values"])
            check(fields[-3]["display"], "Applied!")
            check([f["raw"].split("=")[-1] for f in fields[-2:]], case["readback_words_by_page"])
            check([int(f["display"]) for f in fields[-2:]], case["label_44_45"])

    def w890(self):
        for case in self.report("w890")["cases"]:
            want = case["ehv_fields"]
            src = case["input"]
            if "values" in src:
                cap = self.fixture("board-w890-ehv-refresh")
                cap["inputs"]["gamer_values"] = src["values"]
            else:
                cap = self.fixture("board-w890-ehv-ec-refresh")
                bus = src["bus"]
                trace = cap["inputs"]["ec_trace"]
                trace["controller_exponent"] = bus["page_exponents"][0]
                selector = None
                for tx in trace["transactions"]:
                    if tx["op"] == "read-word":
                        tx["value"] = bus["words"][hex(tx["command"])]
                    elif tx["op"] == "write-block":
                        selector = bytes(tx["bytes"]).hex()
                    elif tx["op"] == "read-block":
                        tx["bytes"] = list(bytes.fromhex(bus["blocks"][selector]))
            fields = self.capture("W890 " + case["name"], cap, ok=bool(want))["fields"]
            if want:
                labels = ["IOut Scale", "Temp Scale", "DVID Slew Up", "DVID Slew Down",
                          "VMin", "VMax", "Gamer LL Override MOhms"]
                check([int(f["raw"]) for f in fields[:4]] + [f["display"] for f in fields[4:]],
                      [want[label] for label in labels])
            else:
                check(fields, [])

    def wrx90e(self):
        evidence = self.report("wrx90e")
        for case in evidence["tmc_writes"]:
            cap = self.fixture("board-wrx90e-tmc-state")
            cap["inputs"].update(ec_tmc=case["before"],
                                 reject_tmc_writes=[reg for reg, _, accepted in case["writes"] if not accepted])
            data = self.capture("WRX90E " + case["case"], cap)
            tmc = data["tmc_state"]
            check(tmc["simulated_stored_word"], "0x" + bytes(case["bank3_memory"]).hex())
            check([tmc["grid_6e"], tmc["grid_6f"]], case["independent_grid"]["grid_tmc_cells"])
            check([f["display"] for f in data["fields"] if f["control"] == "label_35"],
                  [str(case["panel_label_35"])])
        for case in evidence["viewer_boundaries"]:
            cap = self.fixture("board-wrx90e-tmc-state")
            if case["published"]:
                # The snapshot supplies this separately observed grid, including a different active bank.
                cap["inputs"]["tmc_grid_bytes"] = case["row6_cols_d_to_f"][1:3]
            else:
                cap["inputs"]["tmc_grid_wait_at"] = case["completed_cells"]
            state = self.capture("WRX90E grid " + case["case"], cap)["tmc_state"]
            check(state["grid_read"], case["published"])
            check([state["grid_6e"], state["grid_6f"]], case["grid_tmc_cells"] if case["published"] else [None, None])

    def trx50(self):
        evidence = self.report("trx50")
        for case in evidence["cases"]:
            cfg = dict(evidence["input"], **case["options"])
            cap = self.fixture("board-trx50-first-apply-full-refresh")
            inp = cap["inputs"]
            full = inp["full_refresh"]
            inp["ec_selector0"] = cfg["selectors"][0]
            inp["ec_selectors"] = {str(i): values for i, values in enumerate(cfg["selectors"][1:], 1)}
            inp["smb_22"] = dict(zip(("1", "2"), cfg["sideband"]))
            inp["enable_ec"] = dict(zip(("5c", "58", "5d", "59"), cfg["initial"]))
            inp["checked"] = cfg["checked"]
            if "readback_byte" in cfg:
                inp["enable_readback"] = cfg["readback_byte"]
            else:
                del inp["enable_readback"]
            if "304" in cfg.get("fields", {}):
                inp["edits"]["lineEdit_17"] = cfg["fields"]["304"]
                inp["ec_tmc"] = [0, 0]
            full["responds_at_d2"] = cfg["d2_present"]
            full["fd1"], full["fd0"] = cfg["clock_planes"]
            full["probe_status"] = 0 if cfg["alt_vrm"] else 1
            full["devices"] = [{"raw": word} for word in cfg["loadline_words"]]
            if cfg.get("action") == "refresh":
                cap["action"] = "full-refresh"
                del inp["edits"], inp["checked"]
            if "previous" in cfg:
                full["prior_display"] = cfg["previous"]
            pending = cfg.get("stalled")
            if pending == "Enable":
                inp["enable_wait"] = {"phase": "refresh", "reg": 0x5d}
            elif pending:
                *source, reg = pending.split(":")
                wait = {"reg": int(reg, 16)}
                if source[0] in ("FD0", "FD1"):
                    wait["clock"] = source[0].lower()
                elif source[0] == "SMB":
                    wait["address"] = int(source[1], 16)
                else:
                    wait["selector"] = int(source[0][1:])
                full["wait"] = wait
            fields = self.capture("TRX50 " + case["case"], cap)["fields"]
            if cap["action"] == "first-apply":
                notice = next(i for i, f in enumerate(fields) if f["display"] == "Applied!")
                fields = fields[notice + 1:]
            updated = [f for f in fields if f["raw"] != "Previous display" and f["display"] != "Waiting for data"]
            def as_text(value):
                return str(value).lower() if isinstance(value, bool) else value
            check([[f["control"], f["display"]] for f in updated], [[k, as_text(v)] for k, v in case["updates"]])
            for f in updated:
                check(f["visible"], f["control"] not in case["hidden"])
            for f in fields:
                if f["raw"] == "Previous display":
                    check(f["display"], case["state"][f["control"]])
            check(sum(f["display"] == "Waiting for data" for f in fields), int(bool(pending)))

    def z790(self):
        evidence = self.report("z790")["replay"]
        for case in evidence["kmod_cases"] + evidence["external_diagnostic_controls"]:
            cap = self.fixture("z790-kmod-tppd-simulated")
            kmod = cap["tppd_mmio"]["kmod_result"]
            runs = case.get("completion_runs", [(case.get("completion"), 1)])
            samples = [f"0x{int(raw, 16):016x}" for raw, count in runs for _ in range(count)]
            kmod["completion_reads"] = samples
            kmod["request_status"] = case.get("fixture_request_status", "error")
            if case["given_return_word"] is None:
                del kmod["returned_word"]
            else:
                kmod["returned_word"] = f"0x{int(case['given_return_word'], 16):016x}"
            name = case.get("case", "request " + kmod["request_status"])
            bank = self.capture("Z790 " + name, cap, "intel-memory-decode")["memory"]["fields"][3]
            low = int(bank["accessor_return"], 16) if bank["accessor_return"] is not None else None
            consumed = case.get("samples_consumed", 1)
            check([bank["display"], low, bank["samples_consumed"], bank["completion_reached"], bank["last_completion"]],
                  [case["display"], case["observed_low_dword"], consumed, case.get("completion_reached", True),
                   samples[consumed - 1] if consumed else None])
            check(bank["confirmed"], case["display"] is not None and kmod["request_status"] == "ok")
        for case in evidence["non_kmod_cases"]:
            cap = self.fixture("z790-kmod-tppd-simulated")
            bank = {"offset": "0x0000e000"}
            if not case["mapping_observed"]:
                bank["mapping_failed"] = True
            elif case["observed_low_dword"] is None:
                bank["read_error"] = True
            else:
                bank["raw"] = f"0x{case['observed_low_dword']:08x}"
            cap["tppd_mmio"] = bank
            value = self.capture("Z790 " + case["case"], cap, "intel-memory-decode")["memory"]["fields"][3]
            check(value["display"], case["display"])

    def x870e(self):
        evidence = self.report("x870e")
        files = self.args.x870e
        for case in evidence["cases"] + evidence["selector_cases"]:
            hob, pm = [files / (case["name"] + ext) for ext in (".hob", ".pm")]
            for path, key in ((hob, "hob_sha256"), (pm, "pm_sha256")):
                check(hashlib.sha256(path.read_bytes()).hexdigest(), case[key])
            data = self.invoke("X870E " + case["name"], "amd-core-status-decode", "--file", hob,
                               "--pm-file", pm, "--pm-version", case["pm_version"], "--pm-row", "2")
            check(data["consumer_nonzero_states"], case["consumer"]["non_fuse_excluded_count"])
            comp = data["pm_row_comparison"]
            check(comp["same_boot_verified"], False)
            for source in case["cells"]:
                target, core = source["target"], source["local_core"]
                dest = next(c for c in comp["cells"] if (c["firmware_target_index"], c["core_bit"]) == (target, core))
                check([dest["hob_state"], dest["pm_core_slot"], dest["byte_offset"], dest["raw_word"]],
                      [source["state"], 8 * source["pm_ccd_slot"] + core, source["row2_offset"], source["row2_word"]])
            if "alternative_metadata_variant_version" in case:
                alternate = case["alternative_metadata_variant_version"]
                # These bytes have the same length for another metadata layout. The CLI supports
                # the source's two reference Granite IDs and reports a format error for that version.
                data = self.invoke("X870E same-length alternate version " + case["name"], "amd-core-status-decode",
                                   "--file", hob, "--pm-file", pm, "--pm-version", alternate, "--pm-row", "2", ok=False)
                check(data["pm_row_comparison"], None)
        for name, case in evidence["ordered_lists"].items():
            data = self.invoke("X870E list " + name, "amd-core-status-decode", "--hob-list", files / (name + ".hobs"),
                               ok=case["status"] == "consumed")
            if case["status"] == "consumed":
                check([data["record_offset"], data["consumer_nonzero_states"]],
                      [case["selected"], case["non_fuse_excluded_count"]])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, required=True)
    parser.add_argument("--reports", type=Path, required=True, help="original replay JSON directory or docs/validation")
    parser.add_argument("--fixtures", type=Path, default=Path(__file__).resolve().parents[1] / "fixtures")
    parser.add_argument("--x870e", type=Path, required=True, help="synthetic HOB/PM pairs and HOB lists from the R3 reference replay")
    parser.add_argument("--scratch", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.cli = args.cli.resolve()
    args.scratch.mkdir(parents=True, exist_ok=True)
    result = {"cli_sha256": hashlib.sha256(args.cli.read_bytes()).hexdigest(), "source_report_sha256": {}, "cases": {}}
    with tempfile.TemporaryDirectory(dir=args.scratch) as directory:
        for board in ("w790", "w890", "wrx90e", "trx50", "z790", "x870e"):
            comp = Comparison(args, Path(directory))
            try:
                getattr(comp, board)()
            except Exception as error:
                raise RuntimeError(f"{board} comparison {comp.current!r}") from error
            result["source_report_sha256"][board] = hashlib.sha256(comp.report_path(board).read_bytes()).hexdigest()
            result["cases"][board] = comp.cases
            print(f"{board}: {len(comp.cases)} CLI comparisons passed", flush=True)
    result["total"] = sum(map(len, result["cases"].values()))
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    print(f"{result['total']} original-instruction / Linux CLI process comparisons passed")


if __name__ == "__main__":
    main()

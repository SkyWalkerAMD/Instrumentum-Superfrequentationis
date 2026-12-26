#!/usr/bin/env python3
"""Compare the public offline tr5_mb manual-clock decoder with both original applications."""
import argparse
from collections import Counter
import json
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
ORACLE = ROOT / "docs/validation/r5-trx50-a-rea.json"
FIXTURE = ROOT / "analysis/fixtures/board-tr5-manual-bclk.json"


def make_capture(source, edits, internal=False):
    cap = json.loads(FIXTURE.read_bytes())
    i = cap["inputs"]
    i.update(source=source, d2_status=int(internal), edits=dict(zip(("d1_5", "d1_6"), edits)),
             fch={"08": 0x11, "10": 0xa4a50f0f, "40": 0x1240}, strap=0, scratch=[0, 0])
    i["pages"].append({"page": 2, "fd1": 25, "fd0": 125, "fraction": 0})
    if source == "windows":
        del i["tr5_bdf"], i["shimada"]
        i.update(root_device_id=0x14a4, tr5_menu_flag=0)
    return cap


def compare(expected, actual, description):
    if expected != actual:
        raise ValueError(f"{description}: expected {expected!r}, observed {actual!r}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("cli", type=Path)
    parser.add_argument("--scratch", type=Path, required=True)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    args.scratch.mkdir(parents=True, exist_ok=True)
    cli = args.cli.resolve()
    oracle = json.loads(ORACLE.read_bytes())
    counts = Counter()
    with tempfile.TemporaryDirectory(dir=args.scratch) as work:
        path = Path(work) / "tr5.json"

        def run(cap, group, valid=True):
            path.write_text(json.dumps(cap), encoding="utf-8")
            proc = subprocess.run([cli, "board-panel-decode", "--file", path], capture_output=True, timeout=30)
            output = json.loads(proc.stdout)
            compare(valid, output["ok"], (group, cap))
            compare(valid, proc.returncode == 0, (group, output))
            counts[group] += 1
            if valid:
                data = output["data"]
                compare(("tr5_mb", True, False), (data["panel"], data["offline"], data["hardware_accessed"]), group)
                return data["fields"]
            return []

        for case in oracle["cases"]:
            c, exp = case["capture"], case["both_native_results"]
            for source in ("linux", "windows"):
                cap = make_capture(source, c["edits"], c.get("internal", False))
                i = cap["inputs"]
                for key in ("wait", "refused", "strap", "scratch", "initial_page", "refused_mmio_writes"):
                    if key in c:
                        i[key] = c[key]
                fields = run(cap, source + "_manual")
                by = {f["control"]: f for f in fields}
                label = (source, c["name"])
                compare(exp["later_display"], [by[k]["display"] for k in ("d1_5", "d1_6")], label)
                compare(exp["wait"], by.get("clock_wait", {}).get("raw"), label)
                compare(exp["final_page"], int(by["selected_page"]["display"]), label)
                compare([[p, page, ok] for p, page, ok in exp["page_selects"]],
                        [[f["control"][:-7], int(f["raw"]), f["display"] == "Accepted"]
                         for f in fields if f["control"].endswith("-select")], label)
                compare([[req[1], req[3], req[4]] for req in exp["apply_requests"]],
                        [[f["control"], f["raw"], f["display"] == "Accepted"]
                         for f in fields if f["control"] in ("write-fd1", "write-fd0")], label)
                compare(exp["scratch_writes"], [[int(f["control"][-1]), int(f["display"],16)]
                        for f in fields if f["control"].startswith("scratch_write_")], label)
                compare(exp["later_refresh_updates"], [[f["control"], f["display"]] for f in fields
                        if f["control"] in ("d1_5","d1_6") and f["raw"] != "Retained edit"], label)
                if c.get("internal"):
                    compare(exp["fch_register_writes"], [[int(f["label"].split()[1],16), int(f["raw"],16),
                            f["display"] == "Accepted"] for f in fields if f["control"].startswith("fch_write_")], label)
                    for reg, value in exp["fch_registers_after"].items():
                        compare(value, int(by[f"fch_{int(reg,16):02x}"]["display"], 16), label)
                else:
                    compare(exp["scratch_after"], [int(by[k]["display"],16) for k in ("scratch0","scratch1")], label)

        for c in oracle["extreme_input_cases"]:
            for source in ("linux", "windows"):
                cap = make_capture(source, [c["edit1_and_edit0"]] * 2, c["internal"])
                cap["inputs"].update(scratch=[0x4d430001,0x42430002], strap=1)
                fields = run(cap, source + "_extreme")
                by = {f["control"]: f for f in fields}
                expected = c[source]
                label = (source, c["edit1_and_edit0"], c["internal"])
                compare(expected["packets"], [f["raw"] for f in fields if f["control"] in ("write-fd1","write-fd0")], label)
                compare(expected["display"], [by[k]["display"] for k in ("d1_5","d1_6")], label)
                if c["internal"]:
                    compare([req[3] for req in expected["fch_fields"]],
                            [int(f["display"],16) for f in fields if f["control"].startswith("fch_field_")], label)
                else:
                    compare([int(v,16) for v in expected["scratch"]],
                            [int(by[k]["display"],16) for k in ("scratch0","scratch1")], label)

        for c in oracle["menu_cases"]:
            cap = make_capture("linux", ["100","100"])
            p = c["inputs"]
            cap.update(dmi_product=p["board"], pci_vendor=p["vendor"])
            cap["inputs"].update(tr5_bdf=p["tr5_bdf"], shimada=p["shimada"])
            run(cap, "linux_menu", c["manual_button_reachable"])
        for c in oracle["windows_menu"]["cases"]:
            cap = make_capture("windows", ["100","100"])
            cap.update(dmi_product=c["dmi"], pci_vendor=int(c["root_vendor"],16))
            cap["inputs"].update(root_device_id=int(c["root_device"],16), tr5_menu_flag=c["raw_global_dword"])
            run(cap, "windows_menu", c["first_branch"] == "tr5_mb")
        for source in ("linux","windows"):
            for c in oracle["constructor_cases_both"]:
                cap = make_capture(source, ["100", "100"], not c["D2_probe"])
                cap["action"] = "manual-bclk-refresh"
                cap["inputs"]["refresh_after_apply"] = False
                by = {f["control"]: f for f in run(cap, source+"_constructor_refresh")}
                compare(c["D2_probe"], by["d1_6"]["visible"], c)
                compare("100", by["d1_5"]["display"], c)
                compare("200", by["d1_6"]["display"], c)

    result = {"checks_by_source_and_path": dict(sorted(counts.items())), "passed_subprocesses": sum(counts.values())}
    if args.output:
        args.output.write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(result))


if __name__ == "__main__":
    main()

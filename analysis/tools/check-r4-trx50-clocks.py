#!/usr/bin/env python3
"""Compare both routed TR5 panels to the original clock constructor and Apply replays."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "analysis" / "fixtures"
REJECT = {"init_page": "step-page", "c0": "step-c0", "c2": "step-c2",
          "fd1_page": "fd1-page", "fd0_page": "fd0-page"}
PRIOR = {"d1_5": "111.25", "d1_6": "222.50"}


def fixture(name):
    return json.loads((FIXTURES / (name + ".json")).read_bytes())


def make_capture(case):
    original, method = case["inputs"], case["qt_method"]
    if method is None:
        cap = fixture("board-trx50-clocks-init-refresh")
        inputs = cap["inputs"]
        inputs["probe_statuses"] = [128 if original.get("d2_present", True) else 129, 129]
        cg = inputs["clock_generator"]
        cg["prior_display"] = PRIOR
        cg["reject_writes"] = [REJECT[op] for op in original.get("reject_clock", [])]
        if "c0_wait_lane" in original:
            cg["pages"][2]["c0"] = case["C0_bytes_delivered_low_first"]
        if original.get("c0_busy"):
            cg["c0_statuses"] = [0] * 52
        if "stalled" in original:
            phase, reg = original["stalled"].split(":")
            cg["wait"] = {"phase": phase.lower(), "reg": int(reg, 16)}
    else:
        cap = fixture("board-trx50-first-apply-full-refresh")
        inputs = cap["inputs"]
        full = inputs["full_refresh"]
        full.update(responds_at_d2=True, prior_display=PRIOR)
        if method == 0:
            cap["action"] = "full-refresh"
        elif method == 2:
            cap["action"] = "loadline-apply"
            inputs.update(fixture("board-trx50-loadline-apply")["inputs"])
            del full["devices"], full["probe_status"]
        if "action_wait" in original:
            phase, reg = original["action_wait"].split(":")
            full["wait"] = {"clock": phase.lower(), "reg": int(reg, 16)}
    return cap


def compare(case, fields):
    def equal(actual, expected):
        if actual != expected:
            raise AssertionError(f"{case['case']}: {actual!r} != {expected!r}")

    # Keep the last state of each edit. D2 failure emits a hide event before
    # the subsequent line-edit update.
    edits = {field["control"]: field for field in fields if field["control"] in PRIOR}
    equal([edits[name]["display"] for name in PRIOR], case["ui_CLK1_CLK0"])
    equal([edits[name]["visible"] for name in PRIOR], [name not in case["hidden"] for name in PRIOR])
    equal(any(f["display"] == "Applied!" for f in fields), case["qt_method"] in (1, 2))
    if case["qt_method"] is not None:
        return
    writes = []
    selectors = {"step-page": "init", "fd1-page": "fd1", "fd0-page": "fd0"}
    for field in fields:
        label = field["label"]
        if label not in selectors and label not in ("step-c0", "step-c2"):
            continue
        page, reg, value = (int(s, 16) for s in re.findall(r"0x[0-9a-f]+", field["raw"]))
        accepted = field["display"].startswith("Accepted")
        if label in selectors:
            equal(reg, 0xfd)
            writes.append(["select", selectors[label], page, value, accepted])
        else:
            writes.append(["write16", page, format(reg, "x"), value, accepted])
            equal(int(field["display"].split()[-1], 16), case["C0_C2_by_page"][page][0 if reg == 0xc0 else 1])
    equal(writes, [op for op in case["bus"] if op[0] in ("select", "write16")])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", required=True, type=Path)
    parser.add_argument("--scratch", required=True, type=Path, help="Existing project-local temporary directory")
    args = parser.parse_args()
    cli = args.cli.resolve()
    oracle = json.loads((ROOT / "docs/validation/r4-trx50-a-rea.json").read_bytes())
    counts = {"trx50": 0, "wrx90e": 0}
    with tempfile.TemporaryDirectory(dir=args.scratch) as work:
        path = Path(work) / "clock.json"
        for case in oracle["clock_cases"]:
            original = make_capture(case)
            for board, dmi in (("trx50", "Pro WS TRX50-SAGE WIFI"), ("wrx90e", "Pro WS WRX90E-SAGE SE")):
                capture = dict(original, board=board, dmi_product=dmi)
                path.write_text(json.dumps(capture), encoding="utf-8")
                proc = subprocess.run([cli, "board-panel-decode", "--file", path], check=True,
                                      capture_output=True, timeout=30)
                output = json.loads(proc.stdout)
                data = output["data"]
                if not output["ok"] or output["error"] or not data["offline"] or data["hardware_accessed"]:
                    raise AssertionError(output)
                compare(case, data["fields"])
                counts[board] += 1
    print(json.dumps(counts))


if __name__ == "__main__":
    main()

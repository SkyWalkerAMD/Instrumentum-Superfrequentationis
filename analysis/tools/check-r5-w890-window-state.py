#!/usr/bin/env python3
"""Compare the W890 public capture handler against the original motherboard and dialog replay."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]
FIXTURES = ROOT / "analysis/fixtures"
REPORT = ROOT / "docs/validation/r5-w890-b-rea.json"
LABELS = ("label_26", "label_27", "label_46", "label_47")
EDITS = ("lineEdit_14", "lineEdit_15", "lineEdit_22", "lineEdit_23")
BUTTONS = {"pushButton_4": ("lineEdit_10", 0), "pushButton_2": ("lineEdit_4", 1),
           "pushButton_3": ("lineEdit_7", 0)}


def capture(action, data):
    return dict(schema=1, board="w890", pci_vendor=32902, gnr_sp=True, action=action, inputs=data)


def board_case(row, witness):
    source, status = row["input"], row["b4_probe_status"]
    a, b = (0xb0, 0xb4) if status & 31 == 0 else (0xa4, 0xa8)
    w0, w1, w2, w3 = source["initial_ocp_words"]
    memory = {(0xa0, 0): w0, (0xa0, 1): 0, (a, 0): w2, (a, 1): w1, (b, 0): w3, (b, 1): 0}
    data = dict(b4_probe_status=status, prior_labels=["prior-" + label for label in LABELS],
                devices=[dict(address=addr, selected_page=0, words=[memory[addr,0], memory[addr,1]])
                         for addr in (0xa0,a,b)])
    expected = {label: value for label, value in zip(LABELS, row["labels"])}
    expected.update(outcome=row["outcome"], ec_gate="0" if row["open_ec_gate"] else "2")
    raw = {}
    attempted = []
    if "edits" in row:
        data["edits"] = dict(zip(EDITS, row["edits"]))
        attempted = [i for i, text in enumerate(row["edits"]) if text]
        data["write_select_accepted"] = [True] * 4
        data["write_accepted"] = [True] * 4
        for seq, control in enumerate(attempted):
            data["write_select_accepted"][control] = seq not in source.get("reject_select", [])
            data["write_accepted"][control] = seq not in source.get("reject_write", [])
        expected["QMessageBox"] = row["information"][1]
        for i, event in zip(attempted, row["writes"]):
            address, cmd, page, word, accepted = event
            assert cmd == 0x46
            raw[f"ocp_write_{i}"] = str(word)
            expected[f"ocp_write_{i}"] = "accepted" if accepted else "rejected"
            if accepted:
                memory[address,page] = word
    data["read_select_accepted"] = [len(attempted) + i not in source.get("reject_select", []) for i in range(4)]
    if "missing" in source:
        i, reg = source["missing"]
        data["read_cut"] = dict(row=i, register=reg)
    if source.get("absent_b0"):
        data["missing_b0_voltage"] = True
    if "busy" in source:
        i, busy = source["busy"]
        data["busy_polls"] = [0] * 4
        data["busy_polls"][i] = busy
    for (addr, page), word in memory.items():
        expected[f"ocp_{addr:#x}_page{page}"] = str(word)
    for op in witness.get("EC_word_reads", []):
        key = "ocp_poll_" + str(op["index"])
        raw[key], expected[key] = str(op["launches"]), str(op["polls"])
    action = "board-ocp-apply" if "edits" in row else "board-ocp-refresh"
    return capture(action, data), expected, raw, True


def dialog_case(row):
    edit, page = BUTTONS[row["button"]]
    input_text = row["vmin_edit"]
    data = dict(button=row["button"], b4_probe_status=row["b4_probe_status"], edits={edit: input_text},
                base_vout_mode=24, base_words=[17,34], base_selected_page=1-page)
    expected, raw = {"refresh_address": hex(row["derived_refresh_target"])}, {}
    words = data["base_words"][:]
    if row["events"]:
        _, select, write, _ = row["events"]
        assert (select[1], write[1], write[2]) == (0x80, 0x80, 0x2b)
        data["select_accepted"], data["word_accepted"] = select[3], write[5]
        raw["vmin_word"] = str(write[4])
        expected["vmin_word"] = "accepted" if write[5] else "rejected"
        if write[5]:
            words[write[3]] = write[4]
    expected.update(base_word_0=str(words[0]), base_word_1=str(words[1]))
    return capture("vrm-vmin-apply", data), expected, raw, True


def reader_case(row):
    target = int(row["target"], 16)
    button = "pushButton_3" if target == 0xa8 else "pushButton_4"
    control, page = BUTTONS[button]
    refresh = json.loads((FIXTURES / row["file"]).read_bytes())["inputs"]
    trace = refresh["ec_trace"]["transactions"]
    mismatch = row["case"] == "motherboard-reroute"
    short = row["case"] == "truncated-block"
    if mismatch:
        for op in trace:
            if "address" in op:
                op["address"] = int(row["captured_target"], 16)
    if short:
        block = next(i for i, op in enumerate(trace) if op["op"] == "read-block")
        trace[block]["bytes"] = trace[block]["bytes"][:3]
        del trace[block+1:]
    data = dict(button=button, edits={control: ""}, base_vout_mode=24, base_words=[0,0],
                base_selected_page=page, independent_refresh=refresh)
    expected = {"vrm_refresh": "short-block-before-index-3" if short else "returned"}
    return capture("vrm-vmin-apply", data), expected, {}, not mismatch


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe", type=Path, required=True,
                   help="analysis/tools/r4-workstation-boundary-probe.cpp linked to the current shared core")
    p.add_argument("--output", type=Path)
    p.add_argument("--check", type=Path)
    args = p.parse_args()
    if not __debug__:
        raise RuntimeError("Python assertions must be enabled")
    archive = json.loads(REPORT.read_bytes())
    cases = [board_case(r, archive["transaction_witnesses"].get(r["case"], {})) for r in archive["motherboard_cases"]]
    cases += [dialog_case(r) for r in archive["independent_vmin_cases"]]
    cases += [reader_case(r) for r in archive["independent_dialog_cases"]]
    proc = subprocess.run([str(args.probe.resolve())], input="".join(json.dumps(c[0])+"\n" for c in cases),
                          text=True, capture_output=True, check=True, timeout=60)
    lines = iter(proc.stdout.splitlines())
    for index, (_, expected, raw, valid) in enumerate(cases):
        rc, _, _, n = next(lines).split("\t")
        assert (int(rc) == 0) == valid, (index, rc)
        fields = {}
        for _ in range(int(n)):
            control, value, display, _ = next(lines).split("\t")
            fields[control] = (value, display)
        if valid:
            for control, display in expected.items():
                assert fields[control][1] == display, (index, control, fields[control], display)
            for control, value in raw.items():
                assert fields[control][0] == value, (index, control, fields[control], value)
        else:
            assert not fields
    assert not list(lines)
    result = dict(source_sha256=archive["source_elf_sha256"], original_evidence_sha256=hashlib.sha256(REPORT.read_bytes()).hexdigest(),
                  motherboard=len(archive["motherboard_cases"]), independent_vmin=len(archive["independent_vmin_cases"]),
                  independent_reader=len(archive["independent_dialog_cases"]), matched=len(cases))
    if args.check:
        assert json.loads(args.check.read_bytes())["original_comparisons"] == result
    if args.output:
        args.output.write_text(json.dumps(result, indent=2)+"\n", encoding="utf-8")
    print(json.dumps(result))


if __name__ == "__main__":
    main()

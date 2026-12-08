#!/usr/bin/env python3
"""Compare W790's simulated four-edit Apply with every archived original ELF execution."""
import argparse
from dataclasses import asdict
import hashlib
import json
from pathlib import Path
import re
import runpy
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
ORACLE = "docs/validation/r5-w790-b-rea.json"
TEST = "gui/tests/r5_w790_b_core_test.cpp"
FIXTURES = (
    "analysis/fixtures/board-w790-faon-ehv-combined-apply.json",
    "analysis/fixtures/board-w790-faon-ehv-combined-short-f2.json",
)
FULL_FIXTURES = (
    "analysis/fixtures/board-w790-vrm-second-apply.json",
    "analysis/fixtures/board-w790-vrm-second-short-f2.json",
    "analysis/fixtures/board-w790-vrm-second-refresh-wait.json",
)


def compare(elf_path, binary, scratch):
    native = runpy.run_path(str(ROOT / "analysis/tools/replay-r5-w790-b.py"))
    reference = json.loads((ROOT / ORACLE).read_bytes())
    image = native["ocp"]["Image"](elf_path, reference["elf"]["sha256"])
    panel = native["CombinedPanel"](image, native["OriginalQt"](elf_path))
    hashes, counts = {}, {}
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as work:
        matrix = Path(work) / "combined-apply.jsonl"
        with matrix.open("wb") as stream:
            for group, _, case in native["cases"]():
                trace, page, words, ocp, f2, labels = panel.execute(case)
                row = {"input": asdict(case), "trace": trace, "final_page": page, "loadline_words": words,
                       "ocp_words": ocp, "device_f2_hex": [b.hex() for b in f2], "label_44_to_47": labels}
                line = native["canonical"](row) + b"\n"
                hashes.setdefault(group, hashlib.sha256()).update(line)
                counts[group] = counts.get(group, 0) + 1
                stream.write(line)
        digests = {group: digest.hexdigest() for group, digest in hashes.items()}
        if digests != reference["ordered_trace_sha256"] or counts != reference["counts"]:
            raise ValueError("Original trace groups differ from the checked-in ELF replay")
        output = subprocess.check_output([str(binary.resolve()), str(matrix)], text=True).strip()
    totals = re.fullmatch(r"(\d+) simulated combined Apply captures passed, (\d+) invalid captures rejected\n"
                          r"(\d+) original traces matched the combined Apply simulator", output)
    if not totals or int(totals[3]) != sum(counts.values()):
        raise ValueError("The C++ comparison did not consume every original case: " + output)
    full_output = subprocess.check_output([str(binary.resolve()), "--eight", *(str(ROOT / f) for f in FULL_FIXTURES)],
                                          text=True).strip()
    full = re.fullmatch(r"(\d+) eight-edit simulated cases, (\d+) invalid captures rejected, "
                        r"(\d+) public fixtures passed", full_output)
    if not full or int(full[3]) != len(FULL_FIXTURES):
        raise ValueError("The eight-edit public fixture check did not complete")
    return {
        "platform": "W790", "track": "B", "base_commit": "33c1619482f32c0d048db14caeff9a0b892f5286",
        "hardware_accessed": False, "action": "faon-ehv-combined-apply", "panel": "w790_mb",
        "controls": ["lineEdit_20", "lineEdit_21", "lineEdit_22", "lineEdit_23"],
        "cli_options": ["--faon-ll", "--ehv-ll", "--faon-ocp", "--ehv-ocp"],
        "original_replay": ORACLE, "original_elf_sha256": reference["elf"]["sha256"],
        "original_apply_rva": "0xa2da80", "original_refresh_rva": "0xa2c390",
        "core_test": TEST,
        "reproduce": "python -B analysis/tools/check-r5-w790-combined.py --elf ORIGINAL_ELF "
                     "--core-test R5_W790_B_CORE_TEST --scratch SCRATCH --check docs/validation/r5-w790-b-sim.json",
        "standalone_valid_captures": int(totals[1]), "standalone_invalid_captures_rejected": int(totals[2]),
        "original_paired_captures": int(totals[3]), "paired_by_group": counts,
        "paired_scope": "The C++ decoder is called once per original replay. Compare physical data pages, "
                        "selector outcomes, attempted writes, F2 payloads, notice, buffered reads, "
                        "range/observation boundaries, published or retained label strings, and final mock state. "
                        "EC bank hold/restore transfers are covered in the original trace hashes.",
        "ordered_original_trace_sha256": digests,
        "fixtures": {f: hashlib.sha256((ROOT / f).read_bytes()).hexdigest() for f in FIXTURES},
        "full_second_apply": {
            "action": "vrm-second-apply", "elf_apply_rva": "0xa2da80", "windows_apply_rva": "0xd5aed0",
            "adversarial_replay": "analysis/tools/check-r5-w790-adversarial.py",
            "standalone_valid_captures": int(full[1]), "standalone_invalid_captures_rejected": int(full[2]),
            "public_fixtures_checked": int(full[3]), "public_edit_override": {"lineEdit_23": "1234", "label_47": "1234"},
            "fixtures": {f: hashlib.sha256((ROOT / f).read_bytes()).hexdigest() for f in FULL_FIXTURES},
            "controls_in_write_order": ["lineEdit_12", "lineEdit_13", "lineEdit_14", "lineEdit_15",
                                        "lineEdit_20", "lineEdit_21", "lineEdit_22", "lineEdit_23"],
            "refresh_word_order": ["be LL0", "be LL1", "bc LL0", "bc LL1", "be OCP0", "be OCP1", "bc OCP0", "bc OCP1"],
            "label_publish_order": ["label_24", "label_25", "label_26", "label_27", "label_44", "label_45", "label_46", "label_47"],
            "nominal_displays": [7, 6, 127, 490, 2, 8, 701, 802],
            "capture": "Eight original edits execute on two independently latched VRM devices. Both 0xbe load-line "
                       "writes patch F2 and independently select page 0 for the word. The two 0xbe load-line "
                       "readers also both request page 0. Device 0xbc uses its existing four-edit behavior. "
                       "A short BC F2 preserves prior BE writes and stops before the notice. "
                       "An unavailable last BC word occurs after the notice and before all eight labels. "
                       "Optional 0xbe OCP read_ports use the selected source_build and the shared EC word helper.",
            "legacy_quirk": {"w790_fivra_loadline_word_writes_page_zero": "At ELF 0x3c4788 or PE RVA 0x447222, "
                             "the FIVRA LL writer requests page zero independently of its earlier page-one F2 patch."},
        },
        "capture": {
            "device": "At address 0xbc, loadline_words and ocp_words each contain two physical page words. "
                      "The optional f2_by_page contains returned vectors for pages 0 and 1. A null page means "
                      "its F2 response is unrecorded. initial_page is needed when a transfer uses an otherwise unknown page.",
            "select_accepts": "Ten optional fixed-site Boolean outcomes in Apply order: FAON LL selects 0/0, "
                              "EHV LL selects 1/0, OCP writes select 0/1, refresh selects 0/1/0/1. Default all true.",
            "write_accepts": "Five optional fixed-site Boolean outcomes: FAON F2, FAON LL, EHV LL, FAON OCP, EHV OCP. "
                             "Skipped empty controls leave the assignments of later outcomes intact.",
            "refresh_words_returned": "0 to 4, default 4. A cutoff before a returned word records the pending read, "
                                      "the preceding buffered reads and any prior_labels. Applied! has already appeared.",
            "f2_boundary": "A vector of length below 14 stops at index max(10,length). The FAON word, later edits, "
                           "EC restore, notice and refresh have not run. The normal EC reader requests 20 bytes. "
                           "Short and oversized vectors are injected at the return boundary.",
        },
        "legacy_quirk": reference["legacy_quirk"],
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for arg in ("--elf", "--core-test", "--scratch"):
        p.add_argument(arg, type=Path, required=True)
    p.add_argument("--output", type=Path)
    p.add_argument("--check", type=Path)
    args = p.parse_args()
    result = compare(args.elf, args.core_test, args.scratch)
    data = (json.dumps(result, indent=2) + "\n").encode("utf-8")
    if args.check and args.check.read_bytes() != data:
        raise ValueError("Archived W790 combined Apply comparison changed")
    if args.output:
        args.output.write_bytes(data)
    elif not args.check:
        print(data.decode("utf-8"), end="")
    else:
        print(result["original_paired_captures"], "original W790 traces matched the simulated Apply")


if __name__ == "__main__":
    main()

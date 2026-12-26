#!/usr/bin/env python3
"""Verify the six R6 platform captures using offline octool-cli subprocesses."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

from test_r4_platforms import Cases, displays, fixture, read
from test_six_platforms import FIXTURES


def fields(result):
    return {row["control"]: row for row in result["fields"]}


def expect(result, expected):
    values = displays(result, *expected)
    assert values == list(expected.values()), (tuple(expected), values, expected)


def pm_file(cases, track, name, path, ok=True):
    env = os.environ.copy()
    for key in ("DISPLAY", "WAYLAND_DISPLAY", "QT_QPA_PLATFORM", "DBUS_SESSION_BUS_ADDRESS"):
        env.pop(key, None)
    proc = subprocess.run([cases.binary, "amd-pm-decode", "--file", str(path)], env=env, text=True,
                          capture_output=True, timeout=20)
    assert (proc.returncode == 0) == ok and not proc.stderr, (proc.returncode, proc.stdout, proc.stderr)
    result = json.loads(proc.stdout)
    assert result["schema_version"] == 1 and result["command"] == "amd-pm-decode"
    assert result["ok"] is ok and (result["error"] == 0) == ok
    data = result["data"]
    assert data["offline"] and not data["table_read_attempted"] and not data["direct_register_access"]
    cases.passed.setdefault(track, []).append(name)
    return data["pm"]


def wrx90_peripherals(cases):
    track = "WRX90E A"
    checks = (
        ("r6-wrx90-indexed-writes-1405", {"index": "0x24", "index_cache": "0x0325", "queued_word": "0x0151",
                                          "request_word": "0x0151", "active_word": "0x0150", "index_status": "0x01"}),
        ("r6-wrx90-timer-borrow-1405", {"increments": "65536", "counter": "0x0007", "timer_poll": "Returned"}),
        ("r6-wrx90-startup-gpio-1405", {"startup_slot": "Called", "gpio_04": "0x20", "gpio_34": "0x43",
                                        "gpio_64": "0xDF"}),
        ("r6-wrx90-scheduled-index-1405", {"schedule_flags": "0x20", "dirty_slot_byte": "0xA0",
                                           "dirty_peer_byte": "0x10", "index_cache": "0x0150",
                                           "queued_word": "0x01B5", "request_word": "0xA55A"}),
    )
    for name, expected in checks:
        data = cases.board(track, name, fixture(name))
        expect(data, {"tmc_peripherals_1405." + key: value for key, value in expected.items()})
    wrong = read(fixture("r6-wrx90-timer-borrow-1405"))
    wrong.update(board="trx50", dmi_product="Pro WS TRX50-SAGE WIFI")
    cases.board(track, "1405 peripheral capture rejects TRX50", cases.edited_capture(wrong), ok=False)


def wrx90_fch(cases):
    track = "WRX90E B"
    path = fixture("r6-wrx90-b-fch-apply")
    data = cases.board(track, "two independent FCH reads after partial writes", path)
    expect(data, {"fch_read_index": "5", "fch_read_fraction": "3", "d1_5": "97.1875", "d1_6": "87.25"})
    assert fields(data)["d1_6"]["visible"] is False
    assert len([key for key in fields(data) if key.startswith("fch_write_")]) == 8
    edited = cases.board(track, "Apply uses edited CLK1 but publishes separate replies", path,
                         ("--panel-edit", "d1_5=150.5"))
    assert fields(edited)["clk1_setter"]["raw"] == "150.5"
    expect(edited, {"d1_5": "97.1875"})
    first = cases.board(track, "first refresh has no setter and clears its gate at the tail",
                        fixture("r6-wrx90-b-fch-refresh"))
    assert "clk1_setter" not in fields(first)
    expect(first, {"d1_5": "100.938", "refresh_clock_gate_after": "0"})
    short = cases.board(track, "missing second FCH read retains prior text", fixture("r6-wrx90-b-fch-pending"))
    expect(short, {"fch_read_fraction": "Awaiting reply", "d1_5": "144.125"})


def w890_vcore(cases):
    track = "W890 A"
    full = cases.board(track, "B0 and AC values publish at the end of refresh", fixture("r6-w890-vcore2-refresh"))
    expect(full, {"label_9": "3400", "label_18": "250", "qt_setters": "19"})
    short = cases.board(track, "AC short block retains both labels after B0 returned",
                        fixture("r6-w890-vcore2-ac-short"))
    expect(short, {"label_9": "prior B0", "label_18": "prior AC", "qt_setters": "0", "first_returned": "3400",
                   "outcome": "vector-range-error", "ec_gate": "0"})


def w890_rails(cases):
    track = "W890 B"
    path = fixture("r6-w890-rail-apply")
    full = cases.board(track, "FAON writes base 0x80 and refreshes controller A4", path)
    expect(full, {"rail_write_address": "128", "rail_read_address": "164", "rail_write_vmin": "256",
                  "rail_published": "42", "lineEdit_10": "500"})
    assert fields(full)["comboBox_15"]["raw"] == "4"
    edited = cases.board(track, "CLI edit uses the selected FAON row", path, ("--panel-edit", "lineEdit_10=750"))
    expect(edited, {"rail_write_vmin": "384"})
    short = cases.board(track, "partial EHV refresh retains three published rows", fixture("r6-w890-rail-short"))
    expect(short, {"rail_published": "21", "rail_outcome": "vector-range-error", "pushButton_3": "Applied!"})
    modes = cases.board(track, "four constructor modes independently scale the refresh groups", fixture("r6-w890-rail-modes"))
    expect(modes, {"lineEdit": "500", "lineEdit_2": "1000", "rail_write_vmin": "256"})


def w790_loadline(cases):
    track = "W790 A"
    path = fixture("r6-w790-vrm-loadline-apply")
    full = cases.board(track, "standalone FIVRA and EHV both read the updated line", path)
    expect(full, {"lineEdit_6": "19.98", "lineEdit_9": "19.98"})
    edited = cases.board(track, "second value replaces the signed edit before readback", path,
                         ("--panel-edit", "lineEdit_6=1.25"))
    expect(edited, {"lineEdit_6": "1.25", "lineEdit_9": "1.25"})
    short = cases.board(track, "short BC block preserves both BC loadline texts", fixture("r6-w790-vrm-loadline-short"))
    expect(short, {"lineEdit_12": "old-lineEdit_12", "lineEdit_9": "old-lineEdit_9"})


def w790_mc_vccd(cases):
    track = "W790 B"
    path = fixture("r6-w790-mc-vccd-apply")
    expect(cases.board(track, "fifth edit writes the MC VCCD rail", path), {"label_12": "1220"})
    edited = cases.board(track, "1189 is read back in ten-millivolt increments", path,
                         ("--panel-edit", "lineEdit_5=1189"))
    expect(edited, {"label_12": "1180"})
    short = cases.board(track, "PE readback stops after one byte", fixture("r6-w790-mc-vccd-short"))
    expect(short, {"label_12": "old MC_VCCD", "pushButton": "Applied!", "mc_vccd_state": "missing_high_byte"})
    expect(cases.board(track, "refresh without edits", fixture("r6-w790-mc-vccd-refresh")), {"label_12": "1200"})


def trx50_fallback(cases):
    track = "TRX50 B"
    path = fixture("r6-trx50-fallback-vrm-apply")
    full = cases.board(track, "fallback window sources last loadline edit from lineEdit_13", path)
    expect(full, {"word_ec-smb_a0_1_28": "51253", "value_lineEdit_15": "6"})
    assert fields(full)["value_lineEdit_15"]["raw"] == "lineEdit_13"
    edited = cases.board(track, "editing lineEdit_13 changes page-one output", path,
                         ("--panel-edit", "lineEdit_13=2"))
    expect(edited, {"word_ec-smb_a0_1_28": "51395"})
    wait = cases.board(track, "EC remains stopped after the AMD words", fixture("r6-trx50-fallback-vrm-wait"))
    expect(wait, {"ec_mode": "0", "word_amd-smb_40_1_46": "0"})
    assert fields(wait)["wait"]["label"] == "lineEdit_15 ec-ram mode"
    assert fields(wait)["refresh_dispatch"]["raw"] == "0"
    retry = cases.board(track, "AMD status recheck launches a third page transfer",
                        fixture("r6-trx50-fallback-amd-status"))
    expect(retry, {"amd_lineEdit_11_page_launches": "3", "amd_lineEdit_11_page_done_reads": "6",
                   "amd_lineEdit_11_page_launch_0": "Rejected, page 0", "amd_lineEdit_11_page_launch_2": "Accepted, page 1",
                   "amd_lineEdit_11_word_state": "timeout", "amd_lineEdit_11_word_done_reads": "21"})
    assert fields(retry)["refresh_dispatch"]["raw"] == "1"
    pending = cases.board(track, "capture ends during the second AMD status recheck",
                          fixture("r6-trx50-fallback-amd-pending"))
    expect(pending, {"amd_lineEdit_11_word_state": "pending-recheck", "amd_lineEdit_11_word_launches": "2",
                     "word_amd-smb_40_1_46": "4464"})
    assert fields(pending)["refresh_dispatch"]["raw"] == "0"


def trx50_power(cases):
    track = "TRX50 A"
    full = cases.board(track, "fallback window reads voltage and loadline fields", fixture("r6-trx50-fallback-power"))
    assert full["panel"] == "tr5_mb"
    expect(full, {"label_8": "870", "label_40": "0", "label_20": "1", "label_21": "8", "label_27": "7"})
    short = cases.board(track, "clock edit publishes before an incomplete supply read",
                        fixture("r6-trx50-fallback-power-short"))
    expect(short, {"d1_5": "102", "label_8": "previous Vcore", "power_ec_mode": "0"})
    path = fixture("r6-trx50-mb2-paged-apply")
    board = cases.board(track, "primary window applies the two loadline pages", path)
    assert board["panel"] == "tr5_mb2"
    expect(board, {"pushButton_2": "Applied!", "label_20": "1", "label_27": "8"})
    edited = cases.board(track, "editing the accepted second page changes label_27", path,
                         ("--panel-edit", "lineEdit_13=2"))
    expect(edited, {"label_27": "2"})


def z790_refresh(cases):
    track = "Z790 A"
    command = "intel-memory-decode"
    data = cases.call(track, "six adjacent fields and two independently returned tREFi values",
                      command, fixture("r6-z790-refresh-rows"))["memory"]
    assert [row["display"] for row in data["fields"][5:13]] == [11, 1365, 130, 6, 11, 57, 214375, 69664]
    assert data["trefi_comparison"] == "different"
    short = cases.call(track, "twelfth MMIO request stops window publication",
                       command, fixture("r6-z790-refresh-wait"))["memory"]
    assert [row["buffered"] for row in short["fields"][5:11]] == [11, 1365, 130, 6, 11, 57]
    assert all(row["display"] is None for row in short["fields"][:12])


def z790_ocmb(cases):
    track = "Z790 B"
    bulk = fields(cases.board(track, "bulk ratio sends a mailbox word even if rejected", fixture("r6-z790-ocmb-bulk")))
    assert (bulk["set_0"]["raw"], bulk["set_0"]["display"]) == ("0x8000001d12345623", "rejected")
    assert bulk["notice"]["display"] == "Applied!"
    selected = fields(cases.board(track, "invalid selector text targets core zero", fixture("r6-z790-ocmb-selected")))
    assert selected["selected_core"]["raw"] == "0" and selected["set_1"]["raw"] == "0x80000011aabbcc37"
    assert "notice" not in selected
    expect(cases.board(track, "independent ratio report retains the fractional part", fixture("r6-z790-ocmb-report")),
           {"ratio": "41.75"})
    short = fields(cases.board(track, "one received byte cannot confirm the mailbox busy flag",
                               fixture("r6-z790-ocmb-short")))
    assert short["boundary"]["raw"] == "unconfirmed_busy"


def x870e_context(cases):
    track = "X870E A"
    full = pm_file(cases, track, "two model rebuild stages after context load",
                   fixture("r6-x870e-context-model"))["granite_context_model"]
    assert full["model"]["point_count"] == 9
    pending = pm_file(cases, track, "partial context restore stops before next target",
                      fixture("r6-x870e-context-wait"))["granite_context_model"]
    assert pending["context"]["stopped_slot"] == 38
    assert pending["context"]["restored_targets"] == [0] and pending["context"]["broadcasts"] == [146]
    for result in (full, pending):
        assert result["same_boot_verified"] is False and result["mp5_commit_verified"] is False


def x870e_common(cases):
    track = "X870E B"
    full = pm_file(cases, track, "SMU common words and three producer mirrors",
                   fixture("r6-x870e-common-services"))
    words = full["common_service_words"]
    assert [words["word_" + str(i)]["raw_word"] for i in (288, 289, 294)] == [0, 16777217, 0]
    compare = full["granite_common_services_comparison"]
    assert compare["word_294"]["mirror_bits"] == [1109917696] * 3
    assert compare["same_boot_verified"] is False and compare["mp5_commit_verified"] is False
    short = pm_file(cases, track, "two bytes of the last common word",
                    fixture("r6-x870e-common-prefix"), ok=False)
    word = short["common_service_words"]["word_294"]
    assert (word["byte_count"], word["raw_bytes"], word["raw_word"]) == (2, "cdab", None)
    truncated_pm = cases.scratch / "common-prefix.pm"
    truncated_pm.write_bytes(bytes.fromhex(read(fixture("r6-x870e-common-prefix"))["raw_hex"]))
    hob = FIXTURES / "granite-hob-pm-target1.hob"
    options = ("--pm-file", str(truncated_pm), "--pm-version", "0x620105", "--pm-target-row", "8")
    target = cases.call(track, "HOB target-row lookup keeps common prefix on a short PM file",
                        "amd-core-status-decode", hob, options, ok=False)
    assert target["pm_target_row_comparison"] is None
    assert target["pm_target_common_service_words"]["word_294"] == word


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    scratch = args.scratch or (FIXTURES.parents[1] / ".tmp-codex/r6-regression/tmp")
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as temporary:
        cases = Cases(str(args.binary.resolve()), Path(temporary))
        wrx90_peripherals(cases)
        wrx90_fch(cases)
        w790_loadline(cases)
        w790_mc_vccd(cases)
        w890_vcore(cases)
        w890_rails(cases)
        trx50_power(cases)
        trx50_fallback(cases)
        z790_refresh(cases)
        z790_ocmb(cases)
        x870e_context(cases)
        x870e_common(cases)
    count = sum(map(len, cases.passed.values()))
    assert len(cases.passed) == 12
    report = {"hardware_accessed": False, "binary_sha256": hashlib.sha256(args.binary.read_bytes()).hexdigest(),
              "passed_subprocesses": count, "by_track": cases.passed}
    if args.output:
        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{count} R6 CLI processes passed")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Exercise the R5 panel and firmware-file inputs using real offline CLI subprocesses."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import zlib

from test_r4_platforms import Cases, displays, fixture, read
from test_six_platforms import FIXTURES


def fields(data):
    return {field["control"]: field for field in data["fields"]}


def w790_vcore(cases):
    name = "W790 A"
    path = fixture("board-w790-vcore-fivra-ocp-windows")
    result = cases.board(name, "Windows mixes EC banks across an OCP word", path)
    assert displays(result, "label_26", "label_27", "pushButton_2") == ["2868", "3071", "Applied!"]
    capture = read(path)
    capture["inputs"]["source_build"] = "linux-1506"
    result = cases.board(name, "Linux reselects bank zero before the high OCP byte", cases.edited_capture(capture))
    assert displays(result, "label_26", "label_27") == ["564", "3071"]
    short = fixture("board-w790-vcore-fivra-ocp-short")
    result = cases.board(name, "Windows missing high byte leaves both labels intact after Apply", short)
    assert displays(result, "label_26", "label_27", "pushButton_2") == ["71", "72", "Applied!"]


def w790_combined(cases):
    name = "W790 B"
    path = fixture("board-w790-faon-ehv-combined-apply")
    result = cases.board(name, "rejected first selector separates F2 and loadline word pages", path)
    labels = ("label_44", "label_45", "label_46", "label_47")
    assert displays(result, *labels, "pushButton_2") == ["7", "8", "701", "802", "Applied!"]
    events = [e for e in result["fields"] if e["control"] == "lineEdit_20"]
    assert any("page1[0xf2]" in e["raw"] for e in events)
    assert any("page0[0x28]" in e["raw"] for e in events)

    short = fixture("board-w790-faon-ehv-combined-short-f2")
    result = cases.board(name, "short block aborts slot before OCP and notification", short)
    assert displays(result, *labels, "f2_range_error") == ["2", "5", "81", "82", "Index 13"]
    assert all(key not in fields(result) for key in ("pushButton_2", "lineEdit_21", "lineEdit_22", "lineEdit_23"))
    result = cases.board(name, "blank first edit bypasses the short block", short,
                         ("--faon-ll", "", "--faon-ocp", "301"))
    assert displays(result, "label_46", "pushButton_2") == ["301", "Applied!"]
    assert "f2_range_error" not in fields(result)
    full_path = fixture("board-w790-vrm-second-apply")
    all_labels = ("label_24", "label_25", "label_26", "label_27", *labels)
    result = cases.board(name, "one Apply processes eight edits across both VRM controllers", full_path)
    assert displays(result, *all_labels) == ["7", "6", "127", "490", "2", "8", "701", "802"]
    result = cases.board(name, "ordinary edit option overrides the eighth edit", full_path, ("--panel-edit", "lineEdit_23=1234"))
    assert displays(result, "label_47") == ["1234"]
    for short_name, notice in (("board-w790-vrm-second-short-f2", False), ("board-w790-vrm-second-refresh-wait", True)):
        result = cases.board(name, short_name, fixture(short_name))
        assert displays(result, *all_labels) == ["old-" + key.split("_")[1] for key in all_labels]
        assert any(e["display"] == "Applied!" for e in result["fields"]) is notice


def wrx90_runtime(cases):
    name = "WRX90E A"
    path = fixture("board-wrx90e-tmc-runtime-1405")
    result = cases.board(name, "timer coalescing, phase gates and explicit slot adjustment", path)
    prefix = "tmc_firmware_1405."
    ids = ("timer0_irqs", "dispatches", "service_calls", "adjust_writes")
    assert displays(result, *(prefix + key for key in ids)) == ["6", "4", "2", "1"]
    words = ("phase", "event_latch", "active", "queued")
    assert [int(n, 16) for n in displays(result, *(prefix + key for key in words))] == [0, 0x82, 0x164, 0x180]

    source = read(path)
    source["inputs"]["tmc_firmware_1405"]["runtime"]["events"] = ["timer0"] * 4 + ["dispatch"] * 4
    result = cases.board(name, "four pending interrupts produce one phase-zero dispatch", cases.edited_capture(source))
    assert displays(result, *(prefix + key for key in ids)) == ["4", "1", "0", "0"]
    assert int(displays(result, prefix + "active")[0], 16) == 0x150
    source["dmi_product"] = "Pro WS TRX50-SAGE WIFI"
    source["board"] = "trx50"
    cases.board(name, "1405 runtime rejects TRX50 at the normal file entry", cases.edited_capture(source), ok=False)

    result = cases.board(name, "slot initialization copies its six-byte output block", fixture("board-wrx90e-tmc-init-1405"))
    assert displays(result, *(prefix + key for key in ("selector_byte", "output_block", "runtime_bounds",
                                                        "active", "pending", "flags"))) == [
        "0x68", "0xA1 0x05 0x01 0x55 0x01 0xFF", "0x0120..0x01FF", "0x0155", "0x00", "0x81"]


def wrx90_bclk(cases):
    name = "WRX90E B"
    path = fixture("board-wrx90e-mb2-apply-bclk-windows")
    result = cases.board(name, "Windows BCLK applies partial edits then independently reads both rows", path)
    assert displays(result, "clk1_setter", "d1_5", "d1_6") == ["Rejected by simulation", "102.1", "93.75"]
    result = cases.board(name, "Windows setter uses the edited text before readback", path, ("--panel-edit", "d1_5=99.25"))
    assert fields(result)["clk1_setter"]["raw"] == "99.25" and result["panel_inputs"]["d1_5"] == "99.25"
    assert displays(result, "d1_5") == ["102.1"]
    capture = read(path)
    capture["inputs"]["original_os"] = "linux"
    result = cases.board(name, "same meta-call closes the Linux window", cases.edited_capture(capture))
    assert displays(result, "qt_metacall") == ["closeEvent"] and "clk1_setter" not in fields(result)
    result = cases.board(name, "input buffer waits after the first Enable transfer", fixture("board-wrx90e-enable-write-pending"))
    assert displays(result, "enable_bank2_58", "enable_bank2_5c") == ["2", "167"]
    assert any(e["control"] == "checkBox" and e["label"] == "Pending Enable write" for e in result["fields"])
    assert all(e["display"] != "Applied!" for e in result["fields"])


def trx50_wait(cases):
    name = "TRX50 B"
    path = fixture("board-trx50-loadline-write-wait")
    for board in ("trx50", "wrx90e"):
        source = read(path)
        if board == "wrx90e":
            source["board"], source["dmi_product"] = board, "Pro WS WRX90E-SAGE SE"
        result = cases.board(name, board + " retains partial writes while second status reply is pending",
                             cases.edited_capture(source))
        writes = {(e["control"], e["display"]) for e in result["fields"] if "[0x28]" in e["raw"]}
        assert {("lineEdit_8", "Accepted by simulation"), ("lineEdit_13", "Rejected by simulation")} <= writes
        assert displays(result, "lineEdit_8", "lineEdit_13", "label_20") == ["4", "7", "old LL0"]
        assert "pushButton_2" not in fields(result)
        raw = {e["raw"] for e in result["fields"]}
        assert {"0xac[0x28]=0xc88c", "0xb0[0x28]=0xc835", "VCore1 word-status"} <= raw


def trx50_manual(cases):
    name = "TRX50 A"
    path = fixture("board-tr5-manual-bclk")
    result = cases.board(name, "alternate tr5_mb window explicitly refreshes both written clock blocks", path)
    assert result["panel"] == "tr5_mb"
    assert displays(result, "pushButton_7", "d1_5", "d1_6") == ["Returned", "124.224", "160"]
    capture = read(path)
    capture["inputs"]["refresh_after_apply"] = False
    result = cases.board(name, "the manual Apply alone leaves the edited texts visible", cases.edited_capture(capture))
    assert displays(result, "d1_5", "d1_6") == ["125", "160"]
    capture["dmi_product"] = "Pro WS TRX50-SAGE WIFI"
    cases.board(name, "normal upper-case TRX50 DMI cannot open the alternate window", cases.edited_capture(capture), ok=False)


def w890_mc(cases):
    name = "W890 A"
    path = fixture("board-w890-vrm-mc-apply")
    result = fields(cases.board(name, "write and refresh target different MC controllers", path))
    assert result["mc_write_address"]["raw"] == "128" and result["mc_refresh_address"]["raw"] == "172"
    assert result["mc_write_dvid"]["raw"] == "233"
    assert [result[key]["raw"] for key in ("comboBox_19", "comboBox_20")] == ["4", "3"]
    result = fields(cases.board(name, "accepted up-DVID edit is independent of the refresh source", path,
                                ("--panel-edit", "comboBox_19=6", "--panel-edit", "lineEdit_13=1200")))
    assert result["mc_write_dvid"]["raw"] == "230"
    assert [result[key]["raw"] for key in ("comboBox_19", "comboBox_20")] == ["4", "3"]
    cases.board(name, "MC row zero rejects row one's widget", path, ("--panel-edit", "comboBox_23=6"), ok=False)
    result = fields(cases.board(name, "short refresh preserves completed MC writes", fixture("board-w890-vrm-mc-apply-short")))
    assert result["mc_refresh_state"]["raw"] == "short-block" and "comboBox_19" not in result


def w890_windows(cases):
    name = "W890 B"
    controls = ("label_26", "label_27", "label_46", "label_47")
    result = cases.board(name, "board OCP applies despite a rejected second page write", fixture("board-w890-ocp-apply"))
    assert displays(result, *controls, "QMessageBox") == ["1", "62004", "3", "4", "Applied!"]
    source = read(fixture("board-w890-ocp-apply"))
    source["inputs"].update(b4_probe_status=64, missing_b0_voltage=True, b0_voltage_select_accepted=False)
    result = cases.board(name, "rejected B0 voltage page still issues the request after Apply", cases.edited_capture(source))
    assert displays(result, "selected_0xb0", "ec_gate", "QMessageBox") == ["0", "0", "Applied!"]
    assert displays(result, *controls) == ["prior-" + key for key in controls]
    assert fields(result)["b0_voltage_read"]["raw"] == "00 00 00 20"
    result = cases.board(name, "short second OCP word retains all prior UI labels", fixture("board-w890-ocp-short"))
    assert displays(result, *controls) == ["prior-" + key for key in controls]
    assert displays(result, "ec_gate") == ["0"]
    result = cases.board(name, "standalone Vmin refresh retains its own controller", fixture("board-w890-vrm-vmin-apply"))
    assert displays(result, "base_word_1", "refresh_address") == ["256", "0xa4"]


def z790_reset(cases):
    name = "Z790 A"
    command = "intel-memory-decode"
    path = fixture("z790-adl-reset-rows-simulated")
    memory = cases.call(name, "five reset and power-down rows from independent MMIO reads", command, path)["memory"]
    names = ["reset_on_command", "reset_delay", "tCAL", "tXPDLL", "tXP"]
    values = [5, 2, 2, 98, 31]
    assert [row["name"] for row in memory["fields"][:5]] == names
    assert [row["display"] for row in memory["fields"][:5]] == values
    assert [row["display"] for row in memory["fields"][5:7]] == [144, 18]
    assert memory["set_text_observed"] and memory["trefsbrd_comparison"] == "different"
    waiting = fixture("z790-adl-reset-rows-wait-simulated")
    memory = cases.call(name, "sixth MMIO wait preserves formatter values before publication", command, waiting)["memory"]
    assert [row["buffered"] for row in memory["fields"][:5]] == values
    assert all(row["display"] is None for row in memory["fields"]) and not memory["set_text_observed"]
    capture = read(waiting)
    capture["set_text_observed"] = True
    cases.call(name, "in-flight MMIO capture cannot assert the final GUI publication", command,
               cases.edited_capture(capture), ok=False)


def z790_tvb(cases):
    name = "Z790 B"
    def values(row):
        return row["raw"], row["display"]
    result = fields(cases.board(name, "two TVB bit edits use independent replies and acceptance", fixture("z790-tvb-write")))
    assert values(result["bit3_set"]) == ("0x8000001912345608", "rejected")
    assert values(result["bit4_set"]) == ("0x80000019aaaaaab0", "accepted")
    assert values(result["notice"]) == ("Write", "Applied!")
    result = fields(cases.board(name, "TVB report displays bit four from the unconfirmed final reply", fixture("z790-tvb-report")))
    assert result["report_bit4"]["label"] == "TVB VMax Sress Disabled" and result["report_bit4"]["display"] == "1"
    assert values(result["report_word"]) == ("0x800000fe00000012", "unconfirmed")
    result = fields(cases.board(name, "first TVB edit survives truncation before second operand", fixture("z790-tvb-write-truncated")))
    assert values(result["bit3_set"]) == ("0x8000001900000038", "accepted") and result["awaiting"]["raw"] == "bit4.operand"
    assert "notice" not in result and "bit4_set" not in result
    result = cases.board(name, "malformed unsigned edit follows the original QString conversion", fixture("z790-tvb-write"),
                         ("--panel-edit", "lineEdit_2=bad"))
    edited = fields(result)
    assert (int(edited["bit3_set"]["raw"], 16) & 8, int(edited["bit4_set"]["raw"], 16) & 16) == (0, 0)


def x870e_shaper(cases):
    name = "X870E B"
    command = "amd-curve-shaper-preview"
    local = cases.scratch / "smu-local.bin"
    packed = (FIXTURES / "granite-shaper-upload-local.qz").read_bytes()
    raw = zlib.decompress(packed[4:])
    assert len(raw) == int.from_bytes(packed[:4], "big")
    local.write_bytes(raw)
    partial = FIXTURES / "granite-shaper-mp5-partial-r5.bin"
    result = cases.call(name, "seven MP5 cell matches admit a prefix of at most two tiers",
                        command, local, ("--mp5-file", str(partial)), option="--smu-local")
    assert result["mp5_tier_match_masks"] == [7, 7, 1, 0, 0]
    assert result["mp5_max_possible_completed_tiers"] == 2 and result["mp5_matched_points"] == 7
    assert result["same_boot_verified"] is False and result["mp5_commit_verified"] is False
    truncated = cases.scratch / "mp5-short.bin"
    truncated.write_bytes(partial.read_bytes()[:-4])
    rejected = cases.call(name, "missing last MP5 float rejects the offline comparison", command, local,
                          ("--mp5-file", str(truncated)), ok=False, option="--smu-local")
    assert rejected["same_boot_verified"] is False
    apob = FIXTURES / "granite-apob-pair-r4.apob"
    hob = FIXTURES / "granite-apob-prefix-pointer-short-r5.hoblist"
    rejected = cases.call(name, "descriptor prefix with half a pointer cannot identify an APOB buffer",
                          "amd-topology-decode", apob, ("--descriptor-hob", str(hob)), ok=False)
    pair = rejected["apob_pair"]
    assert not pair["descriptor_found"] and not pair["same_boot_verified"] and not pair["pointer_dereferenced"]
    prefix = pair["descriptor_prefix"]
    assert (prefix["offset"], prefix["hob_length"], prefix["captured_bytes"]) == (8, 40, 36)
    assert prefix["support_byte"] == 128 and prefix["declared_bytes"] == 0xffffffff and prefix["pointer"] is None
    assert prefix["provider_support_gate"] == "pointer_missing"


def x870e_pm(cases):
    name = "X870E A"
    def decode(label, path):
        env = os.environ.copy()
        for key in ("DISPLAY", "WAYLAND_DISPLAY", "QT_QPA_PLATFORM", "DBUS_SESSION_BUS_ADDRESS"):
            env.pop(key, None)
        process = subprocess.run([cases.binary, "amd-pm-decode", "--file", str(path)],
                                 env=env, capture_output=True, text=True, timeout=20, check=True)
        result = json.loads(process.stdout)
        assert not process.stderr and result["schema_version"] == 1 and result["command"] == "amd-pm-decode"
        assert result["ok"] and result["error"] == 0
        data = result["data"]
        assert data["offline"] and not data["table_read_attempted"] and not data["direct_register_access"]
        cases.passed.setdefault(name, []).append(label)
        return data["pm"]

    path = fixture("x870e-pm-producers-r5")
    pm = decode("replayed sensor producer and power tag match independent PM bytes", path)
    tag = pm["common_word_295"]
    assert (tag["byte_offset"], tag["byte_count"], tag["raw_bytes"], tag["firmware_label"]) == (1180, 4, "44432020", "DC  ")
    assert tag["physical_power_source_verified"] is False
    row = pm["granite_row8_comparison"]
    assert (row["target"], row["slot"], row["byte_offset"], row["simulated_word"]) == (1, 0, 1812, 0x38c80000)
    assert row["matches_table"] and [w["source_updated"] for w in row["windows"]] == [True, False]
    setter = pm["granite_power_tag_comparison"]
    assert setter["flag_after"] == 128 and setter["response_code"] == 255 and setter["matches_table"]

    capture = read(path)
    data = bytearray.fromhex(capture["raw_hex"])
    data[1180:1184] = b"AC\x00 "
    data[1812:1816] = b"\0" * 4
    capture["raw_hex"] = data.hex()
    pm = decode("two independently corrupted PM words disagree", cases.edited_capture(capture))
    assert pm["common_word_295"]["firmware_label"] is None
    assert not pm["granite_row8_comparison"]["matches_table"] and not pm["granite_power_tag_comparison"]["matches_table"]
    hob = FIXTURES / "granite-hob-pm-target1.hob"
    opts = ("--pm-file", str(hob.with_suffix(".pm")), "--pm-version", "0x620105", "--pm-target-row", "8")
    data = cases.call(name, "row eight on a single surviving target occupies PM slot zero",
                      "amd-core-status-decode", hob, opts)
    row = data["pm_target_row_comparison"]
    assert row["row"] == 8 and row["cells"][1]["pm_ccd_slot"] == 0 and row["cells"][1]["byte_offset"] == 1812
    assert not row["same_boot_verified"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--scratch", type=Path)
    args = parser.parse_args()
    directory = args.scratch or (args.output.parent if args.output else FIXTURES.parents[1] / ".tmp-codex/r5-regression/tmp")
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as scratch:
        cases = Cases(str(args.binary.resolve()), Path(scratch))
        w790_vcore(cases)
        w790_combined(cases)
        wrx90_runtime(cases)
        wrx90_bclk(cases)
        trx50_wait(cases)
        trx50_manual(cases)
        w890_mc(cases)
        w890_windows(cases)
        z790_reset(cases)
        z790_tvb(cases)
        x870e_shaper(cases)
        x870e_pm(cases)
    report = {"hardware_accessed": False, "binary_sha256": hashlib.sha256(args.binary.read_bytes()).hexdigest(),
              "passed_subprocesses": sum(map(len, cases.passed.values())), "by_track": cases.passed}
    if args.output:
        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{report['passed_subprocesses']} R5 CLI processes passed")


if __name__ == "__main__":
    main()

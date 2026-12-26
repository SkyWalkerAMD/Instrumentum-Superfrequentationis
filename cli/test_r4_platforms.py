#!/usr/bin/env python3
"""Check round-four captures through the normal command-line subprocess."""
import argparse
import hashlib
import json
from pathlib import Path
import tempfile

from test_six_platforms import FIXTURES, run


class Cases:
    def __init__(self, binary, scratch):
        self.binary = binary
        self.scratch = scratch
        self.passed = {}

    def call(self, track, name, command, path, extra=(), ok=True, option="--file"):
        data = run(self.binary, command, option, path, ok, extra)
        self.passed.setdefault(track, []).append(name)
        return data

    def board(self, track, name, path, extra=(), ok=True):
        return self.call(track, name, "board-panel-decode", path, extra, ok)

    def edited_capture(self, capture):
        path = self.scratch / "capture.json"
        path.write_bytes(json.dumps(capture).encode("utf-8"))
        return path


def fixture(name):
    return FIXTURES / (name + ".json")


def read(path):
    return json.loads(path.read_bytes())


def displays(data, *controls):
    values = {field["control"]: field["display"] for field in data["fields"]}
    return [values[name] for name in controls]


def w790(cases):
    path = fixture("board-w790-faon-ehv-ocp-apply")
    opened = cases.board("W790 A", "OCP writes and subsequent page reads", path)
    assert opened["panel"] == "w790_mb" and opened["ocp_inputs"] == {"lineEdit_22": "3072", "lineEdit_23": "7"}
    assert displays(opened, "lineEdit_22", "lineEdit_23", "pushButton_2", "label_46", "label_47") == [
        "Accepted by simulation", "Rejected by simulation", "Applied!", "3071", str(54321 & 0xfff)]
    assert [f["raw"] for f in opened["fields"][-2:]] == ["0xbc/page0[0x46]=0x0bff", "0xbc/page1[0x46]=0xd431"]
    changed = cases.board("W790 A", "blank FAON and independent EHV override", path,
                          ("--faon-ocp", "", "--ehv-ocp", "0"))
    assert changed["ocp_inputs"] == {"lineEdit_22": "", "lineEdit_23": "0"}
    assert displays(changed, "label_46", "label_47") == [str(61731 & 0xfff), str(54321 & 0xfff)]
    capture = read(path)
    capture["inputs"]["device"]["command"] = 0x28
    assert not cases.board("W790 A", "reject load-line command in OCP path", cases.edited_capture(capture), ok=False)["fields"]
    rejected = cases.board("W790 A", "refused EHV page selection leaves FAON active",
                           fixture("board-w790-faon-ehv-ocp-rejected-select"))
    assert displays(rejected, "label_46", "label_47", "pushButton_2") == ["456", "1110", "Applied!"]
    assert "page0[0x46]" in next(f["raw"] for f in rejected["fields"] if f["control"] == "lineEdit_23")

    path = fixture("board-w790-rails-apply")
    source = read(path)
    opened = cases.board("W790 B", "Linux offset wraps and second rail rejects", path)
    assert opened["rail_inputs"] == source["inputs"]["edits"]
    assert displays(opened, "label_13", "label_14", "label_16", "pushButton") == ["820", "1090", "1040", "Applied!"]
    assert displays(opened, "lineEdit_7") == ["Rejected by simulation"]
    source["inputs"]["source_build"] = "windows-1506"
    changed = cases.board("W790 B", "Windows caps the first rail at 1800", cases.edited_capture(source))
    assert displays(changed, "label_13", "label_14", "label_16") == ["1800", "1090", "1040"]
    changed = cases.board("W790 B", "override blank first and unsigned invalid third", path,
                          ("--pch-v082", "", "--vnn-main", "invalid"))
    assert changed["rail_inputs"]["lineEdit_8"] == "invalid"
    assert displays(changed, "label_13", "label_16") == ["790", "0"]


def w890(cases):
    path = fixture("board-w890-vrm-mc-refresh")
    matrix = read(path)
    data = cases.board("W890 A", "two MC groups with separate DVID selection", path)
    controls = [f["control"] for f in data["fields"]]
    assert controls == [
        "comboBox_17", "comboBox_18", "comboBox_19", "comboBox_20", "lineEdit_13", "lineEdit_14", "lineEdit_15",
        "comboBox_21", "comboBox_22", "comboBox_23", "comboBox_24", "lineEdit_16", "lineEdit_17", "lineEdit_18"]
    raw = [f["raw"] for f in data["fields"]]
    assert raw[2:4] == ["4", "3"] and raw[9:11] == ["6", "11"]
    matrix["inputs"]["gamer_values"][0][5] = 0
    matrix["inputs"]["gamer_values"][1][5] = 0x12
    changed = cases.board("W890 A", "MC0 ignores slot 5 while MC1 consumes it", cases.edited_capture(matrix))
    changed_raw = [f["raw"] for f in changed["fields"]]
    assert changed_raw[2:4] == ["4", "3"] and changed_raw[9:11] == ["2", "1"]
    path = fixture("board-w890-vrm-mc-ec-refresh")
    data = cases.board("W890 A", "EC trace runs both pages", path)
    assert displays(data, "lineEdit_13", "lineEdit_16") == ["281", "500"]
    capture = read(path)
    capture["inputs"]["ec_trace"]["transactions"][5]["bytes"].pop()
    assert not cases.board("W890 A", "short first block withholds both MC groups",
                           cases.edited_capture(capture), ok=False)["fields"]
    path = fixture("board-w890-vrm-address-probe")
    capture = read(path)
    data = cases.board("W890 B", "B4 response remaps two motherboard controllers", path)
    assert displays(data, "0x78c", "0x78d", "0x78e", "0x78f") == ["0xa0", "0xb0", "0xb4", "0xac"]
    assert [f["control"] for f in data["fields"] if not f["visible"]] == ["label_49", "d1_5", "pushButton_7", "label_48", "d1_6"]
    capture["inputs"]["transactions"][-1]["value"] = 0x81
    different = cases.board("W890 B", "fault status keeps two default addresses", cases.edited_capture(capture))
    assert displays(different, "0x78d", "0x78e") == ["0xa4", "0xa8"]
    del capture["inputs"]["transactions"][-1]
    assert not cases.board("W890 B", "missing probe status", cases.edited_capture(capture), ok=False)["fields"]


def tr5(cases):
    path = fixture("board-wrx90e-tmc-firmware-1405")
    capture = read(path)
    data = cases.board("WRX90E A", "host TMC write queues firmware slot 5", path)
    assert displays(data, "tmc_firmware_1405.slot5", "tmc_firmware_1405.active", "tmc_firmware_1405.queued",
                    "tmc_firmware_1405.pending", "tmc_firmware_1405.flags") == ["Queued", "0x0178", "0x0180", "0x20", "0x12"]
    assert data["tmc_state"]["grid_6e"] == "0x01" and data["tmc_state"]["grid_6f"] == "0x80"
    capture["inputs"]["tmc_firmware_1405"]["upper_word"] = 383
    rollback = cases.board("WRX90E A", "out-of-range pair restores active word in EC grid", cases.edited_capture(capture))
    assert displays(rollback, "tmc_firmware_1405.slot5", "label_35") == ["Outside bounds, restored active word", "2400"]
    assert int(rollback["tmc_state"]["simulated_stored_word"], 16) == 368
    capture["board"], capture["dmi_product"] = "trx50", "Pro WS TRX50-SAGE WIFI"
    assert not cases.board("WRX90E A", "board-specific firmware rejected on TRX50", cases.edited_capture(capture), ok=False)["fields"]

    path = fixture("board-wrx90e-constructor-probes")
    capture = read(path)
    data = cases.board("WRX90E B", "D2 absent, 6c returns zero", path)
    assert [f["control"] for f in data["fields"] if not f["visible"]] == ["label_45", "d1_6"]
    assert data["fields"][-2]["display"] == "0xac, 0xb0" and data["fields"][-1]["display"] == "Entered"
    assert any(f["raw"] == "EC[bank=0x00 reg=0x01]=0x00" and f["display"] == "Present" for f in data["fields"])
    capture["inputs"]["probe_statuses"].pop()
    waiting = cases.board("WRX90E B", "second probe lacks its EC byte", cases.edited_capture(capture))
    assert waiting["fields"][-1]["display"] == "No returned byte"
    assert all(f["label"] != "Refresh" for f in waiting["fields"])

    path = fixture("board-trx50-clocks-init-refresh")
    data = cases.board("TRX50 A", "step word and later page write rejected independently", path)
    labels = {f["label"]: f["display"] for f in data["fields"]}
    assert labels["step-c0"] == "Rejected by simulation, stored 0x1001"
    assert labels["step-c2"] == "Accepted by simulation, stored 0x0060"
    assert displays(data, "d1_5", "d1_6") == ["400", "200"]
    capture = read(path)
    capture["inputs"]["probe_statuses"][0] = 0x81
    hidden = cases.board("TRX50 A", "failed D2 hides CLK0 yet performs both reads", cases.edited_capture(capture))
    clocks = [f for f in hidden["fields"] if f["control"] in ("d1_5", "d1_6") and f["display"]]
    assert [f["visible"] for f in clocks] == [True, False]
    assert all(f["label"] != "step-c2" for f in hidden["fields"])

    path = fixture("board-trx50-loadline-apply-full-refresh")
    data = cases.board("TRX50 B", "second Apply updates all labels after modal", path)
    assert len(data["fields"]) == 20
    assert displays(data, "lineEdit_13", "pushButton_2", "label_20", "label_27") == [
        "Rejected by simulation", "Applied!", "2", "6"]
    assert data["fields"][3]["control"] == "d1_5" and data["fields"][-1]["control"] == "checkBox"
    data = cases.board("TRX50 B", "empty edits still show modal and full refresh", path, ("--vcore0", "", "--vcore1", ""))
    assert len(data["fields"]) == 18 and data["fields"][0]["display"] == "Applied!"
    assert displays(data, "label_20", "label_27") == ["4", "6"]


def z790(cases):
    cmd = "intel-memory-decode"
    path = fixture("z790-adl-mmio-rows-simulated")
    source = read(path)
    data = cases.call("Z790 A", "four independent reads before final text publication", cmd, path)["memory"]
    assert [f["name"] for f in data["fields"]] == ["tRPab_ext", "tPPD", "trefsbrd_A0", "trefsbrd"]
    assert [f["buffered"] for f in data["fields"]] == [25, 11, 64, 57]
    assert all(f["display"] is None and f["confirmed"] for f in data["fields"])
    source["set_text_observed"] = True
    del source["mmio_reads"][1]["kmod_result"]["returned_word"]
    fields = cases.call("Z790 A", "missing return word does not erase subsequent observed rows", cmd,
                        cases.edited_capture(source))["memory"]["fields"]
    assert [f["display"] for f in fields] == [25, None, 64, 57] and not fields[1]["confirmed"]
    assert fields[1]["status"] == "completed_value_unknown"
    source["set_text_observed"] = False
    source["capture_timeout"] = True
    source["mmio_reads"] = source["mmio_reads"][:2]
    source["mmio_reads"][1]["kmod_result"]["completion_reads"] = ["0x0000000100000001"]
    fields = cases.call("Z790 A", "full-width completion pending at capture timeout", cmd,
                        cases.edited_capture(source))["memory"]["fields"]
    assert [f["status"] for f in fields] == ["confirmed", "capture_timeout", "not_reached_in_trace", "not_reached_in_trace"]

    path = fixture("z790-adl-primary-simulated")
    source = read(path)
    data = cases.call("Z790 B", "sample independent mailbox index 7 operations", cmd, path)["memory"]
    assert data["format"] == "octool-intel-adl-primary-v1" and data["target_id"] == 3
    assert [f["name"] for f in data["fields"]] == ["TCL", "tRCD", "tRP", "tRAS"]
    assert [f["display"] for f in data["fields"]] == [53, 85, 57, 326]
    assert [int(f["index"], 16) for f in data["fields"]] == [17, 7, 6, 7]
    assert [int(data["fields"][i]["last_reply"], 16) for i in (1, 3)] == [0x2a80000, 0x51800]
    source["transactions"][0]["reads"] = ["0x8000000000350000"] * 101
    fields = cases.call("Z790 B", "101 busy words still supply a display value", cmd,
                        cases.edited_capture(source))["memory"]["fields"]
    assert fields[0]["display"] == 53 and not fields[0]["confirmed"]
    assert fields[1]["display"] == 85 and fields[1]["confirmed"]


def x870e(cases):
    cmd = "amd-core-status-decode"
    for fixture_name, version, expected in (
        ("target1", "0x620105", [None, (0, 0x720, 0x4631d500)]),
        ("dual", "0x620205", [(0, 0x98c, 0x459baa00), (1, 0x990, 0x4631d500)]),
    ):
        hob = FIXTURES / f"granite-hob-pm-{fixture_name}.hob"
        extra = ("--pm-file", str(hob.with_suffix(".pm")), "--pm-version", version, "--pm-target-row", "11")
        row = cases.call("X870E A", f"target row 11 in {fixture_name} PM layout", cmd, hob, extra)["pm_target_row_comparison"]
        assert row["row"] == 11 and row["same_boot_verified"] is False and row["post_average_multiplier"] == 100
        assert [c["firmware_target_index"] for c in row["cells"]] == [0, 1]
        for cell, wanted in zip(row["cells"], expected):
            if wanted is None:
                assert cell["pm_ccd_slot"] is None and cell["byte_offset"] is None and cell["raw_word"] is None
            else:
                assert (cell["pm_ccd_slot"], cell["byte_offset"], int(cell["raw_word"], 16)) == wanted
    row = cases.call("X870E A", "row 4 identifies retained sensor data", cmd, hob,
                     (*extra[:-1], "4"))["pm_target_row_comparison"]
    assert row["legacy_quirk"] == "granite_mp5_target_row4_retains_disabled_sensor" and not row["same_boot_verified"]

    descriptor = FIXTURES / "granite-apob-pair-r4.hoblist"
    path = descriptor.with_suffix(".apob")
    extra = ("--descriptor-hob", str(descriptor))
    data = cases.call("X870E B", "descriptor and independent APOB file", "amd-topology-decode", path, extra)
    pair = data["apob_pair"]
    assert pair["descriptor_offset"] == 8 and pair["support_byte"] == 128 and int(pair["pointer"], 16) == 0x100310000
    assert (pair["declared_bytes"], pair["captured_bytes"], pair["size_matches"]) == (0xffffffff, 488, False)
    assert pair["pointer_dereferenced"] is False and pair["same_boot_verified"] is False
    assert data["same_boot_verified"] is False
    disabled = bytearray(descriptor.read_bytes())
    disabled[32], disabled[72] = 0, 128
    disabled_path = cases.scratch / "disabled-first.hoblist"
    disabled_path.write_bytes(disabled)
    blocked = cases.call("X870E B", "disabled first GUID wins over enabled second GUID", "amd-topology-decode", path,
                         ("--descriptor-hob", str(disabled_path)), ok=False)
    assert blocked["apob_pair"]["descriptor_offset"] == 8 and blocked["apob_pair"]["support_byte"] == 0
    short_path = cases.scratch / "short.apob"
    short_path.write_bytes(path.read_bytes()[:31])
    broken = cases.call("X870E B", "descriptor cannot supply missing external APOB bytes", "amd-topology-decode",
                        short_path, extra, ok=False)
    assert broken["same_boot_verified"] is False


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--scratch", type=Path)
    args = parser.parse_args()
    directory = args.scratch or (args.output.parent if args.output else FIXTURES.parents[1] / ".tmp-codex/r4-regression/tmp")
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as scratch:
        cases = Cases(str(args.binary.resolve()), Path(scratch))
        w790(cases)
        w890(cases)
        tr5(cases)
        z790(cases)
        x870e(cases)
    report = {"hardware_accessed": False, "binary_sha256": hashlib.sha256(args.binary.read_bytes()).hexdigest(),
              "passed_subprocesses": sum(map(len, cases.passed.values())), "by_track": cases.passed}
    if args.output:
        args.output.write_bytes((json.dumps(report, indent=2) + "\n").encode("utf-8"))
    print(f"{report['passed_subprocesses']} R4 CLI processes passed")


if __name__ == "__main__":
    main()

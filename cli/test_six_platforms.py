#!/usr/bin/env python3
"""Exercise six original panel actions through a headless octool-cli process."""
import hashlib
import json
import os
import struct
import subprocess
import sys
import tempfile
import zlib
from pathlib import Path


FIXTURES = Path(__file__).resolve().parents[1] / "analysis" / "fixtures"
BOARDS = (
    ("w790-rails-refresh", "w790_mb", ["790", "1090", "1020"]),
    ("board-w790-loadline-refresh", "w790_mb", ["2", "1"]),
    ("board-w890-vrm-refresh", "w890_vrm_module",
     ["50%", "", "15mV/uS", "2.5 of Up", "12", "24", "1.23457"]),
    ("board-w890-vrm-ec-refresh", "w890_vrm_module",
     ["50%", "50%", "5mV/uS", "Same as Up", "500", "1000", "5"]),
    ("board-w890-vrm-dual-refresh", "w890_vrm_module",
     ["50%", "75%", "", "50%", "12.5mV/uS", "17.5mV/uS", "0.75 of Up", "2.75 of Up",
      "11", "22", "1.25", "31", "42", "2.5"]),
    ("board-w890-vrm-dual-ec-refresh", "w890_vrm_module",
     ["50%", "75%", "", "50%", "12.5mV/uS", "17.5mV/uS", "0.75 of Up", "2.75 of Up",
      "500", "1000", "1.25", "125", "750", "2.5"]),
    ("board-w890-rails-refresh", "w890_mb", ["810", "1060", "-250", "3320", "1770"]),
    ("board-wrx90e-clocks-refresh", "tr5_mb2", ["100", "200"]),
    ("board-wrx90e-vcore0-refresh", "tr5_mb2", ["1535", "35"]),
    ("board-trx50-loadline-apply", "tr5_mb2",
     ["Accepted by simulation", "Rejected by simulation", "Applied!", "2", "6"]),
    ("board-trx50-enable-refresh", "tr5_mb2", ["true"]),
)
REPLAYS = (
    ("fresh", "b392cd155ddeb786a46931e5ac184b3d90f14a60a95b74904d79537ad4d383d4", 530488, 530972),
    ("reversed", "d4612850c5647853426766b710bf72068a852fdc995276a307f34a9d9a59555a", 552932, 548324),
)


def run(binary, command, option, path, ok=True, extra=()):
    env = dict(os.environ)
    for key in ("DISPLAY", "WAYLAND_DISPLAY", "QT_QPA_PLATFORM", "DBUS_SESSION_BUS_ADDRESS"):
        env.pop(key, None)
    proc = subprocess.run([binary, command, option, str(path), *extra], env=env, capture_output=True,
                          text=True, timeout=20)
    assert (proc.returncode == 0) == ok and not proc.stderr, (command, proc.returncode, proc.stderr, proc.stdout)
    result = json.loads(proc.stdout)
    assert result["schema_version"] == 1 and result["command"] == command
    assert result["ok"] is ok and (result["error"] == 0) == ok
    assert result["data"]["offline"] is True and result["data"]["hardware_accessed"] is False
    return result["data"]


def test_boards(binary, scratch):
    capture = scratch / "board.json"
    for name, panel, expected in BOARDS:
        path = FIXTURES / (name + ".json")
        original = json.loads(path.read_text())
        data = run(binary, "board-panel-decode", "--file", path)
        assert (data["board"], data["panel"], data["action"]) == (original["board"], panel, original["action"])
        fields = data["fields"]
        assert [f["display"] for f in fields] == expected, (name, fields)
        assert all(f["visible"] and f["control"] and f["label"] and isinstance(f["raw"], str) for f in fields)
        if name == "board-w790-loadline-refresh":
            assert [(f["control"], f["raw"]) for f in fields] == [
                ("label_24", "0xbe[0x28]=0xc880"), ("label_25", "0xbe[0x28]=0xc880")]
            original["inputs"]["transactions"][5]["value"] = 1
            capture.write_text(json.dumps(original))
            assert run(binary, "board-panel-decode", "--file", capture, False)["fields"] == []
            original["inputs"]["transactions"][5]["value"] = 0
        if original["action"] == "vrm-dual-refresh":
            assert [(f["control"], f["raw"]) for f in fields[:8]] == [
                ("comboBox_13", "2"), ("comboBox_5", "1"), ("comboBox_14", "52"), ("comboBox_6", "1"),
                ("comboBox_15", "4"), ("comboBox_7", "6"), ("comboBox_16", "3"), ("comboBox_8", "11")]
            assert fields[0]["label"].startswith("FAON_1.0v_In") and fields[1]["label"].startswith("FIVRA_1.8V_In")
        if original["action"] == "loadline-apply":
            assert [(f["control"], f["raw"]) for f in fields] == [
                ("lineEdit_8", "0xac[0x28]=0xc8c3"), ("lineEdit_13", "0xb0[0x28]=0xc81c"),
                ("pushButton_2", ""), ("label_20", "0xac[0x28]=0xc8c3"), ("label_27", "0xb0[0x28]=0xc835")]
            edited = run(binary, "board-panel-decode", "--file", path, extra=("--vcore0", "4", "--vcore1", "1"))["fields"]
            assert [(f["raw"], f["display"]) for f in edited] == [
                ("0xac[0x28]=0xc88c", "Accepted by simulation"), ("0xb0[0x28]=0xc8e1", "Rejected by simulation"),
                ("", "Applied!"), ("0xac[0x28]=0xc88c", "4"), ("0xb0[0x28]=0xc835", "6")]
        if original["action"] == "clocks-refresh":
            original["inputs"]["responds_at_d2"] = False
            capture.write_text(json.dumps(original))
            hidden = run(binary, "board-panel-decode", "--file", capture)["fields"]
            assert [(f["display"], f["visible"]) for f in hidden] == [("100", True), ("200", False)]
        if "ec_trace" in original["inputs"]:
            trace = original["inputs"]["ec_trace"]["transactions"]
            last = trace.pop()
            capture.write_text(json.dumps(original))
            assert run(binary, "board-panel-decode", "--file", capture, False)["fields"] == []
            trace.append(last)
        if "gnr_sp" in original:
            original["gnr_sp"] = not original["gnr_sp"]
        else:
            original["dmi_product"] = original["dmi_product"].lower()
        capture.write_text(json.dumps(original))
        assert run(binary, "board-panel-decode", "--file", capture, False)["fields"] == []
    # Keep the W890 selector valid and replay W790's shorter set of EC replies.
    short = json.loads((FIXTURES / "w790-rails-refresh.json").read_text())
    short.update(board="w890", gnr_sp=True)
    capture.write_text(json.dumps(short))
    assert run(binary, "board-panel-decode", "--file", capture, False)["fields"] == []
    short.update(board="w790", gnr_sp=False, action="clocks-refresh",
                 inputs={"fd1": [8, 0, 0, 0, 99], "fd0": [8, 0, 0, 0, 100]})
    capture.write_text(json.dumps(short))
    clocks = run(binary, "board-panel-decode", "--file", capture)["fields"]
    assert [(f["control"], f["display"]) for f in clocks] == [("d1_5", "100.503"), ("d1_6", "99.5025")]
    assert run(binary, "board-panel-decode", "--file", capture, False, ("--vcore1", "1"))["fields"] == []


def test_z790(binary, scratch):
    command = "intel-memory-decode"
    path = FIXTURES / "z790-adl-timings-simulated.json"
    mem = run(binary, command, "--file", path)["memory"]
    assert (mem["presence_mask"], mem["target_id"], mem["controller"], mem["channel"]) == (6, 3, 0, 1)
    assert [(f["name"], f["encoded"], f["display"], f["confirmed"]) for f in mem["fields"]] == [
        ("CMD Rate", 2, 3, True), ("tRPab_ext", 18, 18, True)]
    capture = json.loads(path.read_text())
    path = scratch / "timing.json"
    for replies, expected, displayed in [
        (["0x8000000000000018"] * 101, 4, True),
        (["0x0000000100000000"], 1, True),
        (["0x8000000000000008"], 2, False),
        ([], None, False),
    ]:
        capture["transactions"][0]["reads"] = replies
        path.write_text(json.dumps(capture))
        first, second = run(binary, command, "--file", path)["memory"]["fields"]
        assert (first["display"], first["confirmed"], first["original_display_reached"]) == (expected, False, displayed)
        assert second["confirmed"] and second["display"] == 18
    capture["host_bridge"] = "8086:7a00"
    path.write_text(json.dumps(capture))
    run(binary, command, "--file", path, False)


def test_x870e(binary, scratch):
    command = "amd-curve-shaper-preview"
    path = scratch / "save.bin"
    for name, digest, slot2, slot5 in REPLAYS:
        packed = (FIXTURES / ("granite-shaper-feature-mask-" + name + ".qz")).read_bytes()
        raw = bytearray(zlib.decompress(packed[4:]))
        assert len(raw) == int.from_bytes(packed[:4], "big") and hashlib.sha256(raw).hexdigest() == digest
        path.write_bytes(raw)
        data = run(binary, command, "--save-area", path)
        assert (data["saved_feature_mask_offset"], data["save_area_offset"]) == (slot2, slot5)
        assert data["saved_feature_mask"] == "0x8000000100000100" and data["saved_feature_8"] is True
        assert len(data["points"]) == 15
        raw[slot2 + 1] = 0
        path.write_bytes(raw)
        clear = run(binary, command, "--save-area", path)
        assert clear["saved_feature_mask"] == "0x8000000100000000" and clear["saved_feature_8"] is False
        assert clear["points"] == data["points"]
        struct.pack_into("<I", raw, 0x80228, slot5)
        path.write_bytes(raw)
        overlap = run(binary, command, "--save-area", path)
        assert overlap["saved_feature_8"] is None and overlap["saved_feature_mask"] is None
        assert overlap["points"] == data["points"]
        path.write_bytes(raw[:-1])
        assert run(binary, command, "--save-area", path, False)["points"] == []


def test_z790_tppd(binary, scratch):
    path = FIXTURES / "z790-tppd-sources-simulated.json"
    capture = json.loads(path.read_text())
    memory = run(binary, "intel-memory-decode", "--file", path)["memory"]
    mailbox, mapped = memory["fields"][2:]
    assert (mailbox["name"], mailbox["source"], mailbox["display"]) == ("tPPD", "intel_adl_memtime::timings_adl3", 7)
    assert (mapped["name"], mapped["source"], mapped["display"]) == ("tPPD", "intel_memtime::timings_adl", 11)
    assert memory["tppd_comparison"] == "different" and mailbox["confirmed"] and mapped["confirmed"]
    path = scratch / "tppd.json"
    capture["tppd_mmio"]["raw"] = "0x00700000"
    path.write_text(json.dumps(capture))
    memory = run(binary, "intel-memory-decode", "--file", path)["memory"]
    assert [f["display"] for f in memory["fields"][2:]] == [7, 7] and memory["tppd_comparison"] == "same"
    del capture["tppd_mmio"]
    path.write_text(json.dumps(capture))
    memory = run(binary, "intel-memory-decode", "--file", path)["memory"]
    assert memory["tppd_comparison"] == "missing" and memory["fields"][2]["display"] == 7
    assert memory["fields"][3]["display"] is None and not memory["fields"][3]["confirmed"]
    capture["tppd_mmio"] = {"offset": "0x0000e000", "mapping_failed": True}
    path.write_text(json.dumps(capture))
    memory = run(binary, "intel-memory-decode", "--file", path)["memory"]
    assert memory["tppd_comparison"] == "unconfirmed" and memory["fields"][2]["display"] == 7
    assert memory["fields"][3]["display"] == 0 and not memory["fields"][3]["confirmed"]


def test_x870e_upload(binary, scratch):
    host_path, local_path = scratch / "host.bin", scratch / "smu-local.bin"
    local = None
    for tag, path, digest in [
        ("host", host_path, "39e4932d88dd332d5c368e1e27a2d01e9849854a16337b61d43d7917273e137f"),
        ("local", local_path, "5266293b45e92a8561d6f8d900f7407c9801e433f67c6b73b61d2adba11e5d1b"),
    ]:
        packed = (FIXTURES / ("granite-shaper-upload-" + tag + ".qz")).read_bytes()
        raw = zlib.decompress(packed[4:])
        assert len(raw) == int.from_bytes(packed[:4], "big") and hashlib.sha256(raw).hexdigest() == digest
        path.write_bytes(raw)
        if tag == "local":
            local = raw

    command = "amd-curve-shaper-preview"
    options = ("--host-config", str(host_path))
    for index, expected in [
        (None, (15, 15, True)), (0x13993 + 14, (15, 14, False)), (0x134c4 + 0x20, (15, 15, False)),
    ]:
        capture = bytearray(local)
        if index is not None:
            capture[index] ^= 1
        local_path.write_bytes(capture)
        result = run(binary, command, "--smu-local", local_path, extra=options)
        assert (result["host_matching_baselines"], result["host_matching_saved_offsets"],
                result["upload_prefix_matches"]) == expected
        assert result["host_config"] == str(host_path) and result["same_boot_verified"] is False
        points = result["points"]
        assert len(points) == 15 and all(p["baseline_matches"] for p in points)
        assert all(p["host_baseline_count"] == p["baseline_count"] for p in points)
        assert all((p["host_saved_count"] == p["saved_count"]) is p["saved_offset_matches"] for p in points)
        if index == 0x13993 + 14:
            assert points[-1]["saved_offset_matches"] is False
    local_path.write_bytes(local[:-1])
    assert run(binary, command, "--smu-local", local_path, False, options)["points"] == []
    local_path.write_bytes(local)
    mp5 = scratch / "receiver.bin"
    mp5.write_bytes(bytes(60))
    both = run(binary, command, "--smu-local", local_path, extra=(*options, "--mp5-file", str(mp5)))
    assert both["host_matching_baselines"] == both["host_matching_saved_offsets"] == 15
    assert both["upload_prefix_matches"] is True and both["same_boot_verified"] is False
    assert both["mp5_file"] == str(mp5) and both["mp5_capture_identity_verified"] is False
    assert isinstance(both["mp5_matched_points"], int) and len(both["points"]) == 15
    host_path.write_bytes(host_path.read_bytes()[:0x593])
    assert run(binary, command, "--smu-local", local_path, False, options)["points"] == []


def test_first_apply(binary, scratch):
    cmd = "board-panel-decode"
    wrx = FIXTURES / "board-wrx90e-first-apply.json"
    trx = FIXTURES / "board-trx50-first-apply.json"
    rejected = FIXTURES / "board-trx50-first-apply-rejected.json"
    expected_controls = ["pushButton", "label_8", "label_40", "checkBox"]
    for path, expected in [(wrx, ["Applied!", "1535", "35", "true"]),
                           (trx, ["Applied!", "1535", "35", "true"]),
                           (rejected, ["Applied!", "1535", "35", "true"])]:
        data = run(binary, cmd, "--file", path)
        assert data["panel"] == "tr5_mb2" and data["action"] == "first-apply"
        assert data["requested_enable"] is (path != rejected) and data["enable_readback"] is True
        fields = data["fields"]
        assert [f["control"] for f in fields[-4:]] == expected_controls
        assert [f["display"] for f in fields[-4:]] == expected
        if path != wrx:
            assert [f["raw"] for f in fields[:4]] == [
                "EC[bank=0x02 reg=0x5c]=0xff", "EC[bank=0x02 reg=0x58]=0xaa",
                "EC[bank=0x02 reg=0x5d]=" + ("0xff" if path == rejected else "0xf7"), "EC[bank=0x02 reg=0x59]=0xbb"]
            writes = fields[4:-4]
            if path == rejected:
                assert [f["raw"] for f in writes] == ["EC[bank=0x02 reg=0x59]=0x08", "EC[bank=0x02 reg=0x5d]=0xf7"]
                assert all(f["display"] == "Rejected by simulation" for f in writes)
            else:
                assert [f["raw"] for f in writes] == ["EC[bank=0x02 reg=0x58]=0x02", "EC[bank=0x02 reg=0x5c]=0xfd",
                                                       "EC[bank=0x02 reg=0x59]=0x08", "EC[bank=0x02 reg=0x5d]=0xff"]
                assert all(f["display"] == "Accepted by simulation" for f in writes)
    changed = run(binary, cmd, "--file", wrx, extra=("--vcore0-value", "", "--core0-offset", "-35", "--enable", "off"))
    assert [f["display"] for f in changed["fields"][-4:]] == ["Applied!", "250", "327645", "false"]
    unchecked = run(binary, cmd, "--file", trx, extra=("--enable", "off"))["fields"]
    assert [f["raw"] for f in unchecked[4:-4]] == ["EC[bank=0x02 reg=0x59]=0x08", "EC[bank=0x02 reg=0x5d]=0xf7"]
    assert unchecked[-1]["display"] == "false"
    assert run(binary, cmd, "--file", FIXTURES / "w790-rails-refresh.json", False, ("--enable", "on"))["fields"] == []
    wrong = json.loads(trx.read_text())
    path = scratch / "first.json"
    wrong["inputs"]["reject_enable_writes"] = [92, 89]
    path.write_text(json.dumps(wrong))
    mixed = run(binary, cmd, "--file", path)["fields"]
    assert [f["display"] for f in mixed[4:-4]] == [
        "Accepted by simulation", "Rejected by simulation", "Rejected by simulation", "Accepted by simulation"]
    assert [f["display"] for f in mixed[-4:]] == ["Applied!", "1535", "35", "true"]
    wrong["dmi_product"] = wrong["dmi_product"].lower()
    path.write_text(json.dumps(wrong))
    assert run(binary, cmd, "--file", path, False)["fields"] == []
    complete = FIXTURES / "board-wrx90e-first-apply-all.json"
    changes = ("--field", "lineEdit=", "--field", "lineEdit_2=1250", "--field", "lineEdit_20=10",
               "--field", "lineEdit_21=10", "--field", "lineEdit_22=10", "--field", "lineEdit_23=10",
               "--field", "lineEdit_4=3080")
    updated = run(binary, cmd, "--file", complete, extra=changes)["fields"]
    readings = {f["control"]: f["display"] for f in updated if f["control"].startswith("label_")}
    assert [readings[c] for c in ("label_40", "label_42", "label_47", "label_48")] == ["10", "0", "0", "0"]
    assert readings["label_11"] == "1800" and readings["label_9"] == "1250"
    assert all(f["control"] not in ("lineEdit_21", "lineEdit_22", "lineEdit_23") for f in updated if f["label"] == "EC write")
    assert run(binary, cmd, "--file", complete, False, ("--field", "lineEdit_999=10"))["fields"] == []
    captured = json.loads(wrx.read_text())
    captured["inputs"]["enable_readback"] = 16
    path.write_text(json.dumps(captured))
    observed = run(binary, cmd, "--file", path)
    assert observed["requested_enable"] is True and observed["enable_readback"] is False
    assert observed["fields"][-1]["raw"] == "EC[bank=0x02 reg=0x5d]=0x10"
    del captured["inputs"]["enable_readback"]
    for phase, reg in [("apply", 88), ("refresh", 93)]:
        captured["inputs"]["enable_wait"] = {"phase": phase, "reg": reg}
        path.write_text(json.dumps(captured))
        waiting = run(binary, cmd, "--file", path)
        assert waiting["enable_readback"] is None
        assert waiting["fields"][-1]["label"] == "Pending EC read"
        assert any(f["display"] == "Applied!" for f in waiting["fields"]) is (phase == "refresh")


if __name__ == "__main__":
    executable = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        test_boards(executable, directory)
        test_z790(executable, directory)
        test_x870e(executable, directory)
        test_z790_tppd(executable, directory)
        test_x870e_upload(executable, directory)
        test_first_apply(executable, directory)
    print("Six-platform CLI process checks passed for board controls, Z790 timing captures and X870E Shaper files")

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
    ("board-w790-faon-ehv-loadline-refresh", "w790_mb", ["6", "6"]),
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
    ("board-w890-ehv-refresh", "w890_vrm_module",
     ["50%", "", "12.5mV/uS", "0.75 of Up", "11", "22", "1.25"]),
    ("board-w890-ehv-ec-refresh", "w890_vrm_module",
     ["25%", "", "12.5mV/uS", "0.75 of Up", "281", "750", "6.25"]),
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
        if original["action"] == "faon-ehv-loadline-refresh":
            assert [(f["control"], f["label"]) for f in fields] == [("label_44", "FAON LL"), ("label_45", "EHV LL")]
        if original["action"] == "vrm-ehv-refresh":
            assert [f["control"] for f in fields] == ["comboBox_9", "comboBox_10", "comboBox_11", "comboBox_12",
                                                       "lineEdit_7", "lineEdit_8", "lineEdit_9"]
            assert all(f["label"].startswith("EHV_1.8v_In / ") for f in fields)
            if "selector" in original["inputs"]:
                original["inputs"]["selector"] = 0x78c
                capture.write_text(json.dumps(original))
                assert run(binary, "board-panel-decode", "--file", capture, False)["fields"] == []
                original["inputs"]["selector"] = 0x78e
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
    assert run(binary, "board-panel-decode", "--file", FIXTURES / "board-w890-ehv-ec-short.json", False)["fields"] == []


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


def test_w790_domain_edits(binary):
    cmd, opt = "board-panel-decode", "--file"
    path = FIXTURES / "board-w790-faon-ehv-loadline-apply.json"
    fields = run(binary, cmd, opt, path)["fields"]
    assert [(f["control"], f["display"]) for f in fields] == [
        ("lineEdit_21", "Accepted by simulation"), ("pushButton_2", "Applied!"), ("label_44", "8"), ("label_45", "6")]
    assert fields[0]["raw"] == "select[1,0] 0xbc/page0[0x28]=0xc800"
    assert [f["raw"] for f in fields[-2:]] == ["0xbc/page0[0x28]=0xc800", "0xbc/page1[0x28]=0xc880"]
    edited = run(binary, cmd, opt, path, extra=("--faon-ll", "4", "--ehv-ll", ""))["fields"]
    assert [f["display"] for f in edited[-3:]] == ["Applied!", "4", "6"]
    assert edited[-2]["raw"] == "0xbc/page0[0x28]=0xc8f6"
    assert [f["display"] for f in edited[:-3]] == ["Read in simulation", "Accepted by simulation", "Accepted by simulation"]
    assert [f["raw"] for f in edited[:2]] == ["0xbc/page0[0xf2]=000102030405060708090a0b0c0d0e0f10111213",
                                               "0xbc/page0[0xf2]=00010203040506070809607060aa0e0f10111213"]
    empty = run(binary, cmd, opt, path, extra=("--faon-ll", "", "--ehv-ll", ""))["fields"]
    assert [f["display"] for f in empty] == ["Applied!", "6", "6"]
    rejected = run(binary, cmd, opt, FIXTURES / "board-w790-faon-ehv-loadline-apply-rejected.json")["fields"]
    assert [f["display"] for f in rejected] == ["Read in simulation"] + ["Rejected by simulation"] * 3 + ["Applied!", "6", "6"]
    assert run(binary, cmd, opt, FIXTURES / "board-trx50-loadline-apply.json", False, ("--faon-ll", "4"))["fields"] == []


def test_tr5_full_refresh(binary, scratch):
    path = FIXTURES / "board-trx50-first-apply-full-refresh.json"
    original = json.loads(path.read_text())
    expected = ["100", "200", "1535", "0", "250", "1780", "440", "1100", "995", "2400",
                "35", "5", "10", "327675", "3", "7", "false"]
    controls = ["d1_5", "d1_6", "label_8", "label_9", "label_10", "label_11", "label_12", "label_14",
                "label_25", "label_35", "label_40", "label_42", "label_47", "label_48", "label_20", "label_27", "checkBox"]
    fields = run(binary, "board-panel-decode", "--file", path)["fields"]
    assert len(fields) == 26 and fields[8]["display"] == "Applied!"
    assert [(f["control"], f["display"]) for f in fields[9:]] == list(zip(controls, expected))
    assert [f["visible"] for f in fields[9:]] == [True, False] + [True] * 15
    path = scratch / "tr5-refresh.json"
    original["action"] = "full-refresh"
    del original["inputs"]["checked"], original["inputs"]["edits"]
    path.write_text(json.dumps(original))
    read = run(binary, "board-panel-decode", "--file", path)["fields"]
    assert [f["display"] for f in read] == expected and read[1]["visible"] is False
    original["inputs"]["full_refresh"]["wait"] = {"selector": 2, "reg": 8}
    path.write_text(json.dumps(original))
    partial = run(binary, "board-panel-decode", "--file", path)["fields"]
    assert [f["display"] for f in partial] == ["100", "200", "Waiting for data"]
    del original["inputs"]["full_refresh"]["wait"]
    original["inputs"]["enable_wait"] = {"phase": "refresh", "reg": 93}
    path.write_text(json.dumps(original))
    late = run(binary, "board-panel-decode", "--file", path)["fields"]
    assert [f["display"] for f in late] == expected[:-1] + ["Waiting for data"]
    pending = run(binary, "board-panel-decode", "--file", FIXTURES / "board-trx50-full-refresh-wait.json")["fields"]
    assert [f["display"] for f in pending] == ["100", "48", "1230", "true", "Waiting for data"]
    assert pending[1]["visible"] is False and all(f["raw"] == "Previous display" for f in pending[1:4])
    assert pending[-1]["raw"] == "SMB[0xd2 cmd=0xe0]"


def test_z790_kmod(binary, scratch):
    source = FIXTURES / "z790-kmod-tppd-simulated.json"
    capture = json.loads(source.read_text())
    normal = run(binary, "intel-memory-decode", "--file", source)["memory"]["fields"][3]
    assert normal["backend"] == "kmod" and normal["completion_reached"] and normal["display"] == 11
    assert normal["request_status"] == "error" and not normal["confirmed"] and int(normal["accessor_return"], 16) == 0xb00000
    path = scratch / "kmod.json"
    raw = capture["tppd_mmio"]["kmod_result"]
    for complete, returned, expected, confirmed in [
        ("0x0000000100000001", "0x1234567800b00000", None, False),
        ("0x0000000000000001", None, None, False),
        ("0x0000000000000001", "0x0000000000000000", 0, True),
    ]:
        raw.update(completion_reads=[complete], request_status="ok")
        if returned is None:
            raw.pop("returned_word", None)
        else:
            raw["returned_word"] = returned
        path.write_text(json.dumps(capture))
        observed = run(binary, "intel-memory-decode", "--file", path)["memory"]["fields"][3]
        assert (observed["display"], observed["confirmed"], observed["completion_reached"]) == (
            expected, confirmed, int(complete, 16) == 1)


def test_wrx90e_tmc_grid(binary, scratch):
    command = "board-panel-decode"
    fixture = FIXTURES / "board-wrx90e-tmc-state.json"
    result = run(binary, command, "--file", fixture)
    state = result["tmc_state"]
    assert [int(state[key], 16) for key in ("initial_word", "requested_word", "simulated_stored_word")] == [
        0xa55a, 0x1cd4, 0xa5d4]
    assert state["high_write_accepted"] is False and state["low_write_accepted"] is True
    assert state["grid_requested"] and state["grid_read"] and [state["grid_6e"], state["grid_6f"]] == ["0xA5", "0xD4"]
    assert next(f["display"] for f in result["fields"] if f["control"] == "label_35") == "2400"
    capture = json.loads(fixture.read_text())
    capture["inputs"]["tmc_grid_read"] = False
    capture["inputs"]["tmc_grid_bytes"] = [10, 240]
    path = scratch / "tmc-grid.json"
    path.write_text(json.dumps(capture))
    state = run(binary, command, "--file", path)["tmc_state"]
    assert state["grid_read"] is False and state["grid_6e"] is None and state["grid_6f"] is None
    state = run(binary, command, "--file", path, extra=("--read-tmc-grid",))["tmc_state"]
    assert [state["grid_6e"], state["grid_6f"]] == ["0x0A", "0xF0"] and int(state["simulated_stored_word"], 16) == 0xa5d4
    capture["inputs"]["tmc_grid_wait_at"] = 112
    path.write_text(json.dumps(capture))
    waiting = run(binary, command, "--file", path, extra=("--read-tmc-grid",))["tmc_state"]
    assert waiting["grid_read"] is False and waiting["grid_wait_at"] == 112 and waiting["grid_6e"] is None


def test_x870e_hob_pm_rows(binary, scratch):
    cmd = "amd-core-status-decode"
    single = FIXTURES / "granite-hob-pm-target1.hob"
    ordered = single.with_suffix(".hoblist")
    dual = FIXTURES / "granite-hob-pm-dual.hob"
    for path, option, version, count in [(single, "--file", "0x620105", 7), (ordered, "--hob-list", "0x620105", 7),
                                         (dual, "--file", "0x620205", 12)]:
        raw_path = (single if path == ordered else path).with_suffix(".pm")
        extra = ("--pm-file", str(raw_path), "--pm-version", version, "--pm-row", "2")
        data = run(binary, cmd, option, path, extra=extra)
        row = data["pm_row_comparison"]
        assert data["consumer_nonzero_states"] == count
        assert row["row"] == 2 and row["same_boot_verified"] is False and len(row["cells"]) == 16
        cells = {(c["firmware_target_index"], c["core_bit"]): c for c in row["cells"]}
        last = cells[(1, 7)]
        assert int(last["raw_word"], 16) == 0x425b8000
        if path == dual:
            assert (last["hob_state"], last["pm_core_slot"], last["byte_offset"]) == (0, 15, 0x570)
            a = cells[(0, 7)]
            assert (a["hob_state"], a["pm_core_slot"], a["byte_offset"], int(a["raw_word"], 16)) == (2, 7, 0x550, 0x41b70000)
        else:
            assert (last["hob_state"], last["pei_display"], last["pm_core_slot"], last["byte_offset"]) == (1, " 1 ", 7, 0x510)
            assert cells[(0, 7)]["raw_word"] is None
        if path == ordered:
            assert data["record_offset"] == 592
    raw = bytearray(single.with_suffix(".pm").read_bytes())
    scratch_pm = scratch / "row.pm"
    struct.pack_into("<I", raw, 0x510, 0x7fc01234)
    scratch_pm.write_bytes(raw)
    extras = ("--pm-file", str(scratch_pm), "--pm-version", "0x620105", "--pm-row", "2")
    row = run(binary, cmd, "--file", single, extra=extras)["pm_row_comparison"]
    assert int(row["cells"][-1]["raw_word"], 16) == 0x7fc01234 and row["same_boot_verified"] is False
    scratch_pm.write_bytes(raw[:-1])
    assert run(binary, cmd, "--file", single, False, extras)["pm_row_comparison"] is None
    wrong_width = ("--pm-file", str(dual.with_suffix(".pm")), "--pm-version", "0x620205")
    assert run(binary, cmd, "--file", single, False, wrong_width)["pm_row_comparison"] is None
    strict = ("--pm-file", str(single.with_suffix(".pm")), "--pm-version", "0x620105")
    assert run(binary, cmd, "--file", ordered, False, strict)["pm_row_comparison"] is None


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
        test_w790_domain_edits(executable)
        test_tr5_full_refresh(executable, directory)
        test_z790_kmod(executable, directory)
        test_wrx90e_tmc_grid(executable, directory)
        test_x870e_hob_pm_rows(executable, directory)
    print("Six-platform CLI process checks passed for board controls, Z790 timing captures and X870E Shaper files")

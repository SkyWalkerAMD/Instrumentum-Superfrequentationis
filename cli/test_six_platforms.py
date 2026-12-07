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
    ("board-w890-vrm-refresh", "w890_vrm_module",
     ["50%", "", "15mV/uS", "2.5 of Up", "12", "24", "1.23457"]),
    ("board-w890-vrm-ec-refresh", "w890_vrm_module",
     ["50%", "50%", "5mV/uS", "Same as Up", "500", "1000", "5"]),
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


if __name__ == "__main__":
    executable = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        test_boards(executable, directory)
        test_z790(executable, directory)
        test_x870e(executable, directory)
    print("Six-platform CLI process checks passed for board controls, Z790 timing replies and X870E save areas")

#!/usr/bin/env python3
"""Exercise the shipped R7 captures and editable controls through the headless CLI."""
import argparse
import hashlib
import json
import os
import subprocess
import tempfile
from collections import Counter
from pathlib import Path


def read(path):
    return json.loads(path.read_bytes())


def unique_members(pairs):
    result = dict(pairs)
    assert len(result) == len(pairs), "Duplicate JSON object member in CLI output"
    return result


class Cases:
    def __init__(self, binary, fixtures, scratch):
        self.binary = binary
        self.fixtures = fixtures
        self.scratch = scratch
        self.runs = []
        self.environment = os.environ.copy()
        for key in ("DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS", "QT_QPA_PLATFORM"):
            self.environment.pop(key, None)

    def call(self, name, command, *arguments, code=0):
        proc = subprocess.run([self.binary, command, *arguments], env=self.environment,
                              capture_output=True, encoding="utf-8", timeout=30)
        assert proc.returncode == code and not proc.stderr, (name, code, proc.returncode, proc.stderr, proc.stdout[:1500])
        result = json.loads(proc.stdout, object_pairs_hook=unique_members)
        assert result["schema_version"] == 1 and result["command"] == command, name
        assert result["ok"] is (code == 0) and (result["error"] == 0) == (code == 0), name
        data = result["data"]
        if code == 2:
            assert not data and result["error_message"], name
        else:
            assert data["offline"] is True, name
            if command == "amd-pm-decode":
                assert data["table_read_attempted"] is False and data["direct_register_access"] is False, name
            else:
                assert data["hardware_accessed"] is False, name
        self.runs.append({"case": name, "command": command, "exit": code})
        return data

    def path(self, stem):
        return self.fixtures / ("r7-" + stem + ".json")

    def board(self, name, path, edits=(), code=0):
        arguments = [arg for edit in edits for arg in ("--panel-edit", edit)]
        result = self.call(name, "board-panel-decode", "--file", path, *arguments, code=code)
        if code == 3:
            assert result["fields"] == [] and "panel_inputs" not in result and result["detail"], name
        return result

    def capture(self, value):
        path = self.scratch / "edited.json"
        path.write_text(json.dumps(value, ensure_ascii=False, separators=(",", ":")), encoding="utf-8")
        return path


def fields(result):
    return {row["control"]: row for row in result["fields"]}


def expect(result, expected):
    rows = fields(result)
    for name, display in expected.items():
        assert name in rows, (result["action"], name, list(rows))
        assert rows[name]["display"] == display, (result["action"], name, rows[name], display)


# Fixed comparisons from the per-platform replay and published readback examples.
BOARD_OBSERVATIONS = {
    "wrx90-a-startup-1405": {"tmc_table0_writes": "100", "tmc_timer_counter": "0xF63B"},
    "wrx90-a-service-1405": {"tmc_slot4_active": "0x0148", "tmc_pending_mask": "0x10"},
    "wrx90-b-linux-pending": {"grid_published": "false", "lineEdit_2": "7E"},
    "wrx90-c-sparse": {"label_27": "4", "label_40": "30", "checkBox": "true"},
    "wrx90-d-windows-overlap": {"timer_callbacks": "2", "last_timeout_ms": "6750"},
    "w790-a-faon-ehv-apply": {"faon_grid_index": "151", "ehv_grid_index": "131", "label_11": "1800"},
    "w790-b-voltage-missing-reply": {"capture_state": "awaiting_capture", "label_8": "previous VCore"},
    "w790-c-vrm-retained-page": {"vrm1528_mode_exponent": "-7", "faon_vmin_readback": "3906.25"},
    "w790-d-bclk-pending": {"d1_5": "100.251", "d1_6": "99.875", "capture_state": "awaiting_capture"},
    "w790-mb-voltage-apply": {"label_8": "1770", "label_9": "1830", "label_10": "970", "label_11": "1800"},
    "w790-mb-voltage-pending": {"label_8": "1760", "label_9": "1820", "label_10": "965", "label_11": "1790",
                                "capture_state": "awaiting_capture"},
    "w890-a-board-vcore1": {"label_8": "3050", "label_10": "1525"},
    "w890-b-ec-rails-partial": {"label_13": "820", "label_14": "1050", "label_16": "1350"},
    "w890-c-board-loadline-refresh": {"label_24": "3", "label_25": "8", "label_44": "5", "label_45": "1"},
    "w890-d-board-voltage-partial": {"label_8": "1803", "label_9": "1827", "label_10": "987"},
    "trx50-a-rails-pending": {"rail_status": "pending soc_offset", "label_42": "-3"},
    "trx50-b-fallback-first-apply": {"requested_checkBox": "true", "checkBox": "false", "label_49": "-15"},
    "trx50-c-linux-partial": {"label_32": "6", "label_23": "102", "checkBox": "false"},
    "trx50-d-checkbox-pending": {"label_20": "6", "enable_read_returned": "true", "checkBox": "false"},
    "z790-a-core-frequency": {"frequency_0": "P 4089", "frequency_3": "P 4389"},
    "z790-b-ring-apply": {"domain_2": "Min Ring Ratio", "limit_read_mask": "0x4", "ring_limit_min": "26"},
    "z790-c-adl-times-mc0-ch0": {"report_row_0": "20", "report_row_34": "9", "report_row_36": "190"},
    "z790-d-vf-points-linux": {"core.listWidget.3": "VF Point 3 : 1700MHz : 0mv",
                               "ring.listWidget.3": "VF Point 3 : 1600MHz : 1mv"},
    "x870e-a-pm-ready": {"pending": "false", "reply_divided_bits": "18.203125", "pm_294_bits": "0"},
    "x870e-a-pm-pending": {"pending": "true", "pm_294_bits": "27"},
    "global-bus-ec-w790-short-word": {"label_12_payload": "1/2", "label_12": "1180"},
    "global-bus-smbus-word": {"label_26": "291", "label_26_status": "poll-limit"},
    "global-route-startup-linux": {"action_count": "87", "menu_caption": "CPU Report"},
    "global-route-amd-independent-intel-slot": {"normal_menu": "hidden", "window_1": "adl_mb"},
    "global-route-w890-windows": {"window_1": "w890_mb", "window_2": "w890_vrm_module", "window_3": "gnr_tuners"},
    "global-profiles-notice": {"notice_title": "Write", "notice_text": "Applied!", "information_return": "OK"},
}


def shipped_boards(cases):
    opened = {}
    for path in sorted(cases.fixtures.glob("r7-*.json")):
        capture = read(path)
        if "board" not in capture:
            continue
        name = path.stem[3:]
        data = cases.board("open " + name, path)
        assert (data["board"], data["action"]) == (capture["board"], capture["action"]), name
        assert data["panel"] and data["fields"], name
        for row in data["fields"]:
            assert type(row["visible"]) is bool and all(isinstance(row[k], str) for k in ("control", "label", "raw", "display")), name
        if capture["board"] == "x870e":
            assert data["same_boot_verified"] is False and data["mp5_commit_verified"] is False
        opened[name] = data
    for name, expected in BOARD_OBSERVATIONS.items():
        expect(opened[name], expected)
    expected_action_counts = {"wrx90e": 6, "w790": 8, "w890": 6, "tr5": 5, "trx50": 1, "z790": 7, "x870e": 2, "global": 14}
    for board, minimum in expected_action_counts.items():
        actions = {data["action"] for data in opened.values() if data["board"] == board}
        assert len(actions) >= minimum, (board, actions)
    for name, digest in (("wrx90-b-linux-full", "c7b1799b6e1452911fe8f7d26908d8f8e867a2737a0878550fa8ad5461123160"),
                         ("wrx90-b-linux-pending", "c7b1799b6e1452911fe8f7d26908d8f8e867a2737a0878550fa8ad5461123160"),
                         ("wrx90-b-windows-split", "3e17424b73c2ee159ed3082f8f7ce9a0241e9412e0cc46c82a51d720bbd053dd")):
        grid = fields(opened[name])["textBrowser"]["display"].encode("ascii")
        assert len(grid) == 2873 and hashlib.sha256(grid).hexdigest() == digest, name
    assert fields(opened["global-host-module-version"])["module_version"]["raw"] == "1.0.0"
    assert fields(opened["global-host-token"])["gui_token"]["raw"] == "0x0000000000000007"
    assert fields(opened["x870e-a-pm-ready"])["reply_divided_bits"]["raw"] == "0x4191a000"
    assert fields(opened["x870e-a-pm-pending"])["pm_294_bits"]["raw"] == "0x41d80000"
    held = fields(opened["w790-mb-voltage-pending"])
    assert [held[name + "_reply"]["raw"] for name in ("vcore", "fivra", "faon")] == ["a15b8020", "6e348620", "31ce91b0"]
    assert "ehv_reply" not in held and held["capture_state"]["raw"] == "ehv"
    assert len(opened["wrx90-c-sparse"]["panel_inputs"]) == 16
    assert len(opened["global-profiles-roundtrip"]["panel_inputs"]) == 16
    assert fields(opened["global-profiles-cancel"])["cx15"]["visible"] is False
    return len(opened)


def board_edits(cases):
    edits = [
        ("wrx90-a-apply-1405", ["lineEdit_17=2400"], {"tmc_readback": "0x0180", "tmc_slot_active": "0x0158"}),
        ("wrx90-c-sparse", ["lineEdit_13=1"], {"label_27": "6"}),
        ("w790-a-faon-ehv-apply", ["lineEdit_4=1810"], {"ehv_grid_index": "132", "label_11": "1800"}),
        ("w790-mb-voltage-apply", ["lineEdit=1790", "lineEdit_3=995"], {"label_8": "1770", "label_10": "970"}),
        ("w890-d-board-voltage-apply", ["lineEdit_3=1150"], {"label_10": "1007"}),
        ("z790-b-ring-apply", ["domain_2=10", "lineEdit_2=44"], {"ring_limit_max": "44", "ring_limit_min": "28"}),
        ("global-profiles-roundtrip", ["cx15=+0015"], {"cx15": "+0015", "cx1": "  +0042 ", "cx2": "−8"}),
        ("trx50-b-fallback-first-apply",
         ["lineEdit=1050", "lineEdit_2=1000", "lineEdit_3=1100", "lineEdit_5=1040", "lineEdit_7=1000",
          "lineEdit_4=1818", "lineEdit_12=1008", "lineEdit_17=2375", "lineEdit_20=-5", "lineEdit_21=-10",
          "lineEdit_22=+15", "lineEdit_23=-20", "checkBox=0"],
         {"requested_checkBox": "false", "label_11": "1810", "label_25": "1005", "tmc_stored_word": "380", "label_47": "25"}),
    ]
    for name, overrides, displayed in edits:
        data = cases.board("edit " + name, cases.path(name), overrides)
        expect(data, displayed)
        for entry in overrides:
            key, text = entry.split("=", 1)
            assert data["panel_inputs"][key] == text, (name, key, data["panel_inputs"])
        if name == "global-profiles-roundtrip":
            saved = fields(data)["file_2"]
            assert saved["raw"] == "profile.sav" and saved["display"].splitlines(keepends=True)[15] == "+0015\n"
    capture = read(cases.path("w790-mb-voltage-apply"))
    capture["inputs"]["readbacks"]["ehv"] = None
    held = cases.board("missing fourth motherboard reply", cases.capture(capture))
    expect(held, capture["inputs"]["prior_labels"])
    for name, board, product, overrides, display in (
            ("wrx90-c-sparse", "trx50", "Pro WS TRX50-SAGE WIFI", ["lineEdit_13=1"], {"label_27": "6"}),
            ("trx50-d-opening", "wrx90e", "Pro WS WRX90E-SAGE SE", [], {"published_labels": "14", "checkBox": "true"})):
        capture = read(cases.path(name))
        capture.update(board=board, dmi_product=product)
        expect(cases.board("shared board action " + name, cases.capture(capture), overrides), display)
    for name, override in (("global-profiles-cancel", "cx15=5"), ("x870e-a-pm-ready", "lineEdit=1"),
                           ("z790-c-adl-times-mc0-ch0", "report_row_0=0"), ("w790-mb-voltage-apply", "unknown=0")):
        cases.board("refuse edit " + name, cases.path(name), [override], code=3)
    for name, key, value in (("x870e-a-pm-ready", "dmi_product", "Unknown"),
                             ("x870e-a-pm-ready", "pci_vendor", 32902),
                             ("global-host-token", "action", "unregistered")):
        capture = read(cases.path(name))
        capture[key] = value
        cases.board("refuse " + name + " " + key, cases.capture(capture), code=3)
    cases.board("duplicate panel control", cases.path("wrx90-c-sparse"), ["lineEdit_13=1", "lineEdit_13=2"], code=2)


def intel_memory(cases):
    command = "intel-memory-decode"
    path = cases.path("z790-a-self-refresh")
    capture = read(path)
    memory = cases.call("26 self-refresh rows", command, "--file", path)["memory"]
    rows = memory["fields"]
    assert len(rows) == 26 and memory["format"] == "octool-intel-adl-self-refresh-rows-v1"
    expected = [6808, 418, 109, 7201, 1, 0, 1, 0, 4, 9, 12, 7, 0, 1, 0]
    assert [row["display"] for row in rows[11:]] == expected
    for row, observation in zip(rows, capture["mmio_reads"]):
        assert (row["name"], row["offset"], row["accessor_return"]) == (
            observation["field"], observation["offset"], observation["raw"])
        assert row["original_line"] == f"{row['name']:<50}{row['display']}\n"
    memory["fields"][11]["original_line"] = "untrusted display"
    restored = cases.call("reimport displayed timing rows", command, "--file", cases.capture(memory))["memory"]
    assert restored["fields"][11]["original_line"] == f"{'tXSDLL':<50}6808\n"
    capture["set_text_observed"] = False
    capture["mmio_reads"] = capture["mmio_reads"][:13]
    pending = cases.call("buffered timing prefix", command, "--file", cases.capture(capture))["memory"]
    assert pending["fields"][12]["buffered"] == 418 and pending["fields"][13]["buffered"] is None
    assert all(row["display"] is None and row["original_line"] is None for row in pending["fields"])
    capture["mmio_reads"][12]["field"] = "outside-this-row"
    invalid = cases.call("reject unknown timing row", command, "--file", cases.capture(capture), code=3)
    assert invalid["memory"] is None
    legacy = cases.call("R6 refresh row group", command, "--file", cases.fixtures / "r6-z790-refresh-rows.json")["memory"]
    assert legacy["trefi_comparison"] == "different" and legacy["fields"][5]["display"] == 11
    assert all("original_line" not in row for row in legacy["fields"])


def check_policy(pm):
    rows = pm["fields"]
    assert rows[40]["group"] == "granite_shared_request" and rows[40]["offset"] == "0x0000004c"
    extra = rows[41:]
    assert [int(row["offset"], 16) // 4 for row in extra] == [*range(2, 12), 63, 64, 270, 271, 272]
    assert [row["producer_kind"] for row in extra] == ["direct", "sample_mean"] * 5 + ["direct"] + ["sample_maximum"] * 4
    expected_bits = [0x41a00000, 0x41800000, 0x41c00000, 0x41920000, 0x41e00000, 0x41c00001,
                     0x42a20000, 0x42380001, 0x42b40000, 0x42860000, 0x42c60000, 0x42080000,
                     0x41100000, 0x3f900000, 0x41880000]
    assert [int(row["raw"], 16) for row in extra] == expected_bits
    assert [(extra[n]["stored_value"], extra[n]["unit"]) for n in (0, 11, 13)] == [(20, "unverified"), (34, "A"), (1.125, "V")]
    for row in extra:
        assert row["group"] == "granite_policy_publication" and row["reference_address_space"] == "smu_local"
        assert all(row[key] is False for key in ("same_boot_verified", "mp5_commit_verified", "acquisition_status_verified",
                                                "physical_rail_verified", "runtime_write_enabled", "capture_firmware_verified"))


def check_counters(pm, retained):
    comparison = pm["granite_counter_rates_comparison"]
    target = int(not retained)
    assert (comparison["target"], comparison["compact_ordinal"], comparison["width"]) == (target, 0, 1)
    assert comparison["sample_count"] == len(comparison["samples"]) == (1 if retained else 2)
    assert all(comparison[key] is False for key in ("same_boot_verified", "mp5_commit_verified", "physical_unit_verified",
                                                   "counter_event_verified", "timer_hz_verified", "hardware_accessed"))
    first = comparison["samples"][0]["cores"][0]
    assert first["action"] == ("retained_elapsed_carry" if retained else "gated_zero")
    assert first["pending_ticks"] == (8 if retained else 16)
    assert [len(comparison[key]) for key in ("core_row4", "core_row12")] == [8, 8]
    words = comparison["core_row4"] + comparison["core_row12"] + [comparison["target_row6"]]
    assert all(word["matches_table"] is True and word["simulated_word"] == word["captured_word"] for word in words)
    expected = [0x3fa00000, 0x40d00000, 0x3e800000] if retained else [0x3d133334, 0x42898000, 0x3e000000]
    assert [words[i]["captured_word"] for i in (0, 8, 16)] == expected


def amd_pm(cases):
    command = "amd-pm-decode"
    raw = cases.fixtures / "r7-x870e-b-policy-late-rise.bin"
    pm = cases.call("15 SMU policy publications from raw PM", command, "--file", raw, "--version", "0x620105")["pm"]
    check_policy(pm)
    assert "granite_counter_rates_comparison" not in pm
    for stem in ("gated", "retained"):
        data = cases.call("counter samples " + stem, command, "--file", cases.path("x870e-c-counter-rates-" + stem))
        check_counters(data["pm"], stem == "retained")
    path = cases.path("x870e-platform-policy-counter")
    combined = cases.call("combined PM and counter samples", command, "--file", path)["pm"]
    check_policy(combined)
    check_counters(combined, False)
    original = combined["granite_counter_rates_comparison"]
    combined["granite_counter_rates_comparison"] = {"same_boot_verified": True, "target": 0}
    combined["fields"][41]["stored_value"] = 9999
    restored = cases.call("recompute PM policy and comparisons on import", command, "--file", cases.capture(combined))["pm"]
    assert restored["granite_counter_rates_comparison"] == original
    check_policy(restored)
    capture = read(path)
    capture["granite_counter_rates_input"]["target"] = 2
    bad = cases.call("reject invalid counter target", command, "--file", cases.capture(capture), code=3)
    assert "granite_counter_rates_comparison" not in bad["pm"]


def hob_lists(cases):
    apob = cases.fixtures / "granite-apob-pair-r4.apob"
    core_command, topo_command = "amd-core-status-decode", "amd-topology-decode"
    for name, mask, core_offset, descriptor_offset, size, pointer in (
            ("target1-first", 2, 136, 664, 488, "0x23400000"),
            ("dual-first", 3, 4256, 136, 536, "0x123400000")):
        path = cases.fixtures / ("r7-x870e-d-mixed-" + name + ".hoblist")
        core = cases.call("core HOB " + name, core_command, "--hob-list", path)
        topo = cases.call("topology HOB " + name, topo_command, "--file", apob, "--apob-instance", "0x102", "--descriptor-hob", path)
        pair = core["hob_guid_lookups"]
        assert pair == topo["hob_guid_lookups"] and (pair["captured_bytes"], pair["end_offset"]) == (9440, 9432)
        assert core["record_offset"] == core_offset and int(core["presence_mask"], 16) == mask
        assert topo["apob_pair"]["size_matches"] is (size == 488)
        c, d = pair["core_status"], pair["apob_descriptor"]
        assert c["found"] is True and d["found"] is True and c["presence_mask"] == mask
        assert c["record_offset"] == core_offset and d["record_offset"] == descriptor_offset
        assert c["guid_comparisons"] == ([56, 104, 136] if mask == 2 else [56, 104, 136, 4256])
        assert d["guid_comparisons"] == ([56, 104, 136, 664] if mask == 2 else [56, 104, 136])
        first, second = c["target_local_states"]
        assert first == (None if mask == 2 else [2, 2, 0, 2, 2, 2, 0, 2])
        assert second == ([0, 2, 2, 2, 2, 2, 2, 1] if mask == 2 else [0, 2, 2, 2, 2, 2, 2, 0])
        assert (d["support_byte"], d["declared_bytes"], d["recorded_address"], d["loaded_address"]) == (1, size, pointer, pointer)
        assert all(pair[key] is False for key in ("same_boot_verified", "mp5_commit_verified", "physical_core_binding_verified",
                                                 "installed_dxe_provider_verified", "pointer_dereferenced", "hardware_accessed"))
    source = (cases.fixtures / "r7-x870e-d-mixed-dual-first.hoblist").read_bytes()
    fragment = cases.scratch / "partial.hoblist"
    fragment.write_bytes(source[:-8])
    observed = cases.call("preserve first core from an incomplete list", core_command, "--hob-list", fragment)
    assert observed["record_offset"] == 4256 and "hob_guid_lookups" not in observed
    fragment.write_bytes(source[:4256] + source[-8:])
    missing = cases.call("complete descriptor-only list", core_command, "--hob-list", fragment, code=3)
    assert missing["record_offset"] is None and missing["hob_guid_lookups"]["core_status"]["found"] is False
    assert missing["hob_guid_lookups"]["apob_descriptor"]["record_offset"] == 136
    fragment.write_bytes(source[4256:4256 + 528])
    single = cases.call("R6 single core-status record", core_command, "--file", fragment)
    assert int(single["presence_mask"], 16) == 3 and "hob_guid_lookups" not in single


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--source-root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--fixtures", "--fixture-root", type=Path, help="Shipped capture directory (including R6 examples)")
    parser.add_argument("--scratch", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    fixtures = args.fixtures or args.source_root / "analysis" / "fixtures"
    scratch = args.scratch or args.source_root / ".tmp-codex" / "cli-r7"
    scratch.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=scratch) as temp:
        cases = Cases(args.binary.resolve(), fixtures.resolve(), Path(temp))
        board_count = shipped_boards(cases)
        board_edits(cases)
        intel_memory(cases)
        amd_pm(cases)
        hob_lists(cases)
    report = {"binary_sha256": hashlib.sha256(cases.binary.read_bytes()).hexdigest(), "hardware_accessed": False,
              "board_fixtures": board_count, "passed_subprocesses": len(cases.runs),
              "by_exit": Counter(row["exit"] for row in cases.runs), "runs": cases.runs}
    if args.output:
        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"{len(cases.runs)} R7 CLI processes passed across {board_count} shipped board captures")


if __name__ == "__main__":
    main()

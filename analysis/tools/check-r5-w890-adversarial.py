#!/usr/bin/env python3
"""Compare interleaved W890 panel actions on the original ELF and the shared capture decoder."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess

from capstone import Cs, CS_ARCH_X86, CS_MODE_64


HERE = Path(__file__).resolve().parent
FIX = HERE.parent / "fixtures"
MC_REPLAY = runpy.run_path(str(HERE / "replay-r5-w890-a.py"))
VRM_REPLAY = runpy.run_path(str(HERE / "replay-r5-w890-b.py"))
NAMES = ("vmin", "vmax", "loadline", "iout", "temp", "dvid")
FIELDS = ((0x2b, "word"), (0x24, "word"), (7, "block"), (1, "block"), (2, "block"), (5, "block"))
VMIN_EDITS = {"pushButton_4": "lineEdit_10", "pushButton_2": "lineEdit_4", "pushButton_3": "lineEdit_7"}
MC_CONTROLS = tuple(tuple(f"lineEdit_{13+3*r+i}" for i in range(3)) +
                    tuple(f"comboBox_{17+4*r+i}" for i in range(4)) for r in range(2))


def load(name):
    return json.loads((FIX / ("board-w890-" + name + ".json")).read_bytes())


def digest(obj):
    return hashlib.sha256(json.dumps(obj, separators=(",", ":"), sort_keys=True).encode()).hexdigest()


def capture(action, inputs):
    return {"schema": 1, "board": "w890", "pci_vendor": 0x8086, "gnr_sp": True,
            "action": action, "inputs": inputs}


def instruction_windows(read):
    sites = {
        "MC0 DVID up widget": 0xa4bd23,
        "MC slew base address": 0x3c714a,
        "VMin base address": 0x3adca8,
        "OCP page one returns all sixteen bits": 0x3aed4b,
        "OCP page zero masks to twelve bits": 0x3af220,
        "motherboard Vcore2 callback": 0xa3e192,
        "Vcore2 select page": 0x3cc164,
        "Vcore2 send CD request": 0x3cc1c0,
        "Vcore2 read four CD bytes": 0x3cc1db,
        "second Apply modal": 0xa3fec8,
        "second Apply refresh": 0xa3ff14,
    }
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    anchors = []
    for role, rva in sites.items():
        instruction = next(decoder.disasm(read(rva, 15), rva))
        anchors.append({"role": role, "rva": hex(rva), "bytes": instruction.bytes.hex(),
                        "instruction": instruction.mnemonic + " " + instruction.op_str})
    return anchors


def check_outputs(cases, probe):
    stream = "".join(json.dumps(c["capture"], separators=(",", ":")) + "\n" for c in cases)
    out = subprocess.run([str(probe)], input=stream, encoding="utf8", stdout=subprocess.PIPE, check=True)
    lines = iter(out.stdout.splitlines())
    observations = []
    for c in cases:
        error, panel, _, count = next(lines).split("\t")
        data = [next(lines).split("\t") for _ in range(int(count))]
        fields = {control: (raw, display) for control, raw, display, _ in data}
        if c["panel"] is None:
            assert int(error) != 0, c["name"]
        else:
            assert int(error) == 0 and panel == c["panel"], (c["name"], error, panel)
            for key, (raw, display) in c["expected"].items():
                assert key in fields, (c["name"], key, fields)
                actual = fields[key]
                assert (raw is None or str(raw) == actual[0]) and (display is None or str(display) == actual[1]), (
                    c["name"], key, (raw, display), actual)
            assert not set(c["absent"]).intersection(fields), (c["name"], c["absent"], fields)
        observations.append({"case": c["name"], "source_runs": c["runs"], "public_error": int(error),
                             "asserted_fields": len(c["expected"]), "original_observation_sha256": digest(c["original"])})
    assert next(lines, None) is None
    return observations


def investigate(elf, probe):
    read = MC_REPLAY["w890"].elf_reader(elf)
    mc = MC_REPLAY["mc"]
    code = MC_REPLAY["w890"].instruction_fixture(read, MC_REPLAY["SPANS"])
    ctor = MC_REPLAY["w890"].instruction_fixture(read, mc.BIND)
    init = mc.Init(ctor, read, {(0x80, 0): 0xf8, (0x6c, 0): 0x98, (0x6c, 1): 0x99})
    assert init.run("bind_target")["outcome"] == "mc-target-bound"
    ctl = init.u64(init.u64(init.output + 0x48) + 8)
    original = bytes(init.uc.mem_read(ctl, 0x258))
    assert original[8] == 0x80 and original[0x20a] == 0xac and struct.unpack_from("<i", original, 0x1d4)[0] == -8
    numbers = MC_REPLAY["Numbers"](elf)
    fmt = MC_REPLAY["w890"].qt_module.QtGeneralNumber(elf)
    bqt = VRM_REPLAY["OriginalQt"](elf)
    bcode = VRM_REPLAY["fixture"](read, VRM_REPLAY["SPANS"])
    spans = {name: (start, end - start) for name, (start, end, *_) in VRM_REPLAY["VMIN"].items()}
    spans.update({name: VRM_REPLAY["SPANS"][name] for name in ("vrm192c::stopec", "vrm192c::startec")})
    spans.update(vmin0=(0x3adc90, 0x8d), vmin1=(0x3addb0, 0x90))
    vcode = VRM_REPLAY["fixture"](read, spans)
    routes = {s: VRM_REPLAY["panel_addresses"](read, s) for s in (0x40, 0xe1)}
    cases, witnesses = [], {}

    def save(name, cap, panel, expected, observed, runs, absent=()):
        cases.append(dict(name=name, capture=cap, panel=panel, expected=expected, original=observed, runs=runs, absent=absent))

    def mc_case(sequence, row, state, page, cut, rejected):
        name = f"chain-{sequence}-mc{row}"
        edits = [str(875 + sequence * 7 + row), str(1700 + sequence), "1.40625"]
        combos = [(sequence % 4, row, (5 + row + sequence) % 16, (14 - sequence) % 16),
                  ((sequence + 2) % 4, 1 - row, (11 - sequence) % 16, (4 + sequence) % 16)]
        traced = load("vrm-mc-ec-refresh")["inputs"]
        ops = traced["ec_trace"]["transactions"]
        replies = [op for op in ops if op["op"] == "read-block"]
        # MC0 reads its temperature as DVID. Make its ignored DVID, temperature
        # and both actual write operands deliberately different from MC1.
        for i, value in ((2, 0x74 + sequence), (3, 0xf1 - sequence), (6, 1), (7, 0xa3 + sequence)):
            replies[i]["bytes"][2] = value
        if cut:
            index = ops.index(replies[7])
            replies[7]["bytes"] = replies[7]["bytes"][:3]
            del ops[index + 1:]
        base = {"selected_page": page, "vout_exponent": -8, "initial_gate": 2, "pages": copy.deepcopy(state)}
        controls = MC_CONTROLS[row]
        cap = capture("vrm-mc-apply", dict(row=row, base_0x80=base, refresh_0xac=traced,
                                         edits=dict(zip(controls[:3], edits)), combos=dict(zip(controls[3:], combos[row]))))
        refused = set()
        positions = [("stop", "select", "data", "restore")] * 2 + [("stop", "select", "data", "clear", "restore")] * 4
        offset = 0
        for field, phases in enumerate(positions):
            for k, phase in enumerate(phases):
                if (field, phase) in rejected:
                    base.setdefault("reject", {}).setdefault(phase, []).append(NAMES[field])
                    refused.add(offset + k)
            offset += len(phases)
        m = MC_REPLAY["Button"](code, read, fmt, numbers, original, row, edits, combos, traced["ec_trace"], refused)
        m.write_device_page = page
        outcome = m.run("button" + str(row), instruction_limit=100000)["outcome"]
        assert m.notice == ["Write", "Applied!"] and m.notice_after == len(m.requests)
        assert all(x[1] == 0x80 for x in m.requests if x[0] != "gate")
        words = MC_REPLAY["requested_words"](m.requests)
        expected = {"mc_write_address": (128, "0x80"), "mc_refresh_address": (172, "0xac"),
                  "pushButton_" + str(6 - row): (None, "Applied!"), "mc_base_active_page": (m.write_device_page, None)}
        for key, val in words.items():
            expected["mc_write_" + key] = (val, None)
        for (selected, kind, cmd), val in m.device_state.items():
            state[selected][FIELDS.index((cmd, kind))] = val
        for p, values in enumerate(state):
            expected["mc_base_page_" + str(p)] = (",".join(map(str, values)), None)
        assert words["dvid"] == (combos[row][2] | (combos[row][3] << 4))
        absent = []
        if cut:
            assert outcome == "vector-range-error" and not m.mc_writes
            expected["mc_refresh_state"] = ("short-block", None)
            expected["mc_refresh_gate"] = ("0", None)
            absent = [s for group in MC_CONTROLS for s in group]
        else:
            assert outcome == "mc-refreshed" and len(m.mc_writes) == 14
            expected["mc_refresh_state"] = ("complete", None)
            for rail, field, value in m.mc_writes:
                key = MC_CONTROLS[mc.ROWS.index(rail)][mc.dual.LABELS.index(field)]
                expected[key] = (value, None) if key.startswith("combo") else (None, value)
        observation = {"write": words, "mc_setters": m.mc_writes, "refusals": sorted(refused),
                     "base_pages": copy.deepcopy(state), "outcome": outcome}
        save(name, cap, "w890_vrm_module", expected, observation, 1, absent)
        if sequence == 2:
            witnesses[name] = observation
        return m.write_device_page, cap

    def independent(sequence, name, state, page, route, reject_sel, reject_data):
        _, targets, images = route
        _, _, _, idx, requested = VRM_REPLAY["VMIN"][name]
        source = load("vrm-vmin-apply")
        data = source["inputs"]
        data.pop("independent_refresh")
        text = str(1200 + 17 * sequence)
        data.update(button=name, edits={VMIN_EDITS[name]: text}, base_words=[p[0] for p in state],
                    base_selected_page=page, select_accepted=not reject_sel, word_accepted=not reject_data)
        data["b4_probe_status"] = (0x40, 0xe1)[sequence % 2]
        m = VRM_REPLAY["Vmin"](vcode, read, bqt, targets, images[idx - 1], name, text, reject_sel, reject_data)
        m.selected_pages[0x80] = page
        assert m.run(name)["outcome"] == "next-dialog-control"
        write = next(e for e in m.events if e[0] == "write-word")
        assert write[1:3] == [0x80, 0x2b] and write[3] == (page if reject_sel else requested)
        for (_, slot), value in m.stored.items():
            state[slot][0] = value
        expected = {"vmin_word": (write[4], "accepted" if write[5] else "rejected"),
                  "refresh_address": (hex(targets[idx]), hex(targets[idx])),
                  "base_word_0": (state[0][0], None), "base_word_1": (state[1][0], None)}
        save(f"chain-{sequence}-independent", source, "w890_vrm_module", expected, m.events, 1,
             ("mc_refresh_state", "QMessageBox", "vrm_refresh"))
        if sequence == 2:
            witnesses["chain-2-independent"] = m.events
        return m.selected_pages[0x80], source

    def motherboard(sequence, status, route, cut):
        addresses = route[0]
        data = load("ocp-apply")["inputs"]
        index = sequence % 4
        words = [0x9114 + sequence, 0xf286 + sequence, 0xc397 + sequence, 0x8411 + sequence]
        text = [str(v) for v in (0xf103 + sequence, 0xe214 + sequence, 0xd325 + sequence, 0xc436 + sequence)]
        for device, addr in zip(data["devices"], addresses):
            device["address"] = addr
        data["b4_probe_status"] = status
        data["devices"][0]["words"] = [words[0], 0]
        data["devices"][1]["words"] = [words[2], words[1]]
        data["devices"][2]["words"] = [words[3], 0]
        data["edits"] = dict(zip(VRM_REPLAY["EDITS"], text))
        data["write_accepted"] = [False] * 4 if sequence in (1, 4) else [i != index for i in range(4)]
        data["write_select_accepted"] = [i not in (1, index) for i in range(4)]
        data["read_select_accepted"] = [i != 2 for i in range(4)]
        missing = (1, 5) if cut == 1 else None
        if missing:
            data["read_cut"] = {"row": missing[0], "register": missing[1]}
        if cut == 2:
            data["missing_b0_voltage"] = True
        refusal = {i for i, ok in enumerate(data["write_select_accepted"] + data["read_select_accepted"]) if not ok}
        m = VRM_REPLAY["Board"](bcode, read, bqt, addresses, words, edits=text, reject_select=refusal,
                     reject_write=[i for i, ok in enumerate(data["write_accepted"]) if not ok], missing=missing, absent_b0=cut == 2)
        m.memory.setdefault((addresses[0], 1), 0)
        m.memory.setdefault((addresses[2], 1), 0)
        outcome = m.run("w890_mb::on_pushButton_2_clicked", instruction_limit=65536)["outcome"]
        assert m.message == ["Write", "Applied!"]
        expected = {"outcome": (None, outcome), "QMessageBox": (None, m.message[1]), "ec_gate": (None, m.gate)}
        for k, v in m.labels.items():
            expected[k] = (None, v)
        for (addr, p), v in m.memory.items():
            expected[f"ocp_{addr:#x}_page{p}"] = (v, None)
        for addr in addresses[:3]:
            expected[f"selected_{addr:#x}"] = (m.selected_pages[addr], None)
        saved = {"words": words, "events": m.events, "labels": m.labels, "cut": cut}
        if cut:
            assert all(label.startswith("prior-") for label in m.labels.values())
        else:
            assert outcome == "returned"
        save(f"chain-{sequence}-motherboard", capture("board-ocp-apply", data), "w890_mb", expected, saved, 1,
             ("mc_write_address", "vmin_word"))
        if sequence == 2:
            witnesses["chain-2-motherboard"] = saved
        return capture("board-ocp-apply", data)

    for n in range(8):
        status = (0x40, 0xe1)[n % 2]
        state = [[0x113 + i for i in range(6)], [0x881 + i for i in range(6)]]
        reject = {(0, "select"), (5, "restore")} if n % 3 == 0 else {(1, "data"), (5, "data")}
        if n == 6:
            reject = {(i, phase) for i in range(6) for phase in ("stop", "select", "data", "restore", "clear") if i >= 2 or phase != "clear"}
        page, mc_cap = mc_case(n, 1, state, n % 2, False, reject)
        board_cap = motherboard(n, status, routes[status], 2 if n in (2, 6) else n % 2)
        name = list(VRM_REPLAY["VMIN"])[n % 3]
        page, vmin_cap = independent(n, name, state, page, routes[status], n % 2 == 0, n % 3 == 1)
        mc_case(n, 0, state, page, n % 2 == 1, {(0, "select"), (4, "data")})
        for action, wrong_data in ((mc_cap, vmin_cap), (vmin_cap, board_cap), (board_cap, mc_cap)):
            swapped = copy.deepcopy(action)
            swapped["inputs"] = wrong_data["inputs"]
            save(f"chain-{n}-reject-{swapped['action']}", swapped, None, {}, ["capture-schema-mismatch"], 0)

    # The missing four-byte B0 voltage read is earlier than every OCP read.
    # Even when its preceding page selector was refused, both CD commands
    # still run. Prior OCP activity can therefore leave page zero selected.
    for apply in (False, True):
        for prior in (0, 1):
            for accept in (False, True):
                cap = load("ocp-apply" if apply else "ocp-short")
                data = cap["inputs"]
                data.pop("read_cut", None)
                data.pop("write_accepted", None)
                data["b4_probe_status"] = 0x40
                data["devices"][1]["selected_page"] = prior
                data["missing_b0_voltage"] = True
                data["b0_voltage_select_accepted"] = accept
                if apply:
                    data["edits"] = dict.fromkeys(VRM_REPLAY["EDITS"], "")
                addresses = routes[0x40][0]
                m = VRM_REPLAY["Board"](bcode, read, bqt, addresses, (0xf123, 0xf234, 0xf345, 0xf456),
                               reject_select=() if accept else (0,), absent_b0=True)
                m.selected_pages[0xb0] = prior
                symbol = "w890_mb::on_pushButton_2_clicked" if apply else "w890_mb::refresh"
                outcome = m.run(symbol, instruction_limit=65536)["outcome"]
                selected = m.selected_pages[0xb0]
                assert selected == (1 if accept else prior)
                assert m.events[-4:] == [
                    ["gate", 0], ["select-page", 0xb0, 1, accept, selected],
                    ["write-block", 0xb0, 0xcd, [0, 0, 0, 32]], ["read-block", 0xb0, 0xcd, 4]]
                assert m.message == (["Write", "Applied!"] if apply else [])
                assert not m.accesses and not m.qt_calls and m.gate == 0
                request = m.events[-2][3]
                expected = {"outcome": (None, outcome), "ec_gate": (None, m.gate),
                            "selected_0xb0": (selected, None),
                            "b0_voltage_read": (" ".join(f"{v:02x}" for v in request),
                                                f"{m.events[-1][3]}-byte read requested")}
                expected.update({label: (None, v) for label, v in m.labels.items()})
                if apply:
                    expected["QMessageBox"] = (None, m.message[1])
                name = f"b0-missing-apply-{int(apply)}-old-page-{prior}-accept-{int(accept)}"
                absent = ["ocp_read_0", "ocp_write_0"] + ([] if apply else ["QMessageBox"])
                save(name, cap, "w890_mb", expected, m.events, 1, absent)
                if apply and not prior and not accept:
                    witnesses[name] = {"events": m.events, "retained_page": selected, "labels": m.labels}

    wrong = load("ocp-short")
    wrong["inputs"]["b0_voltage_select_accepted"] = False
    save("reject-voltage-outcome-without-missing-voltage", wrong, None, {}, ["inconsistent-input"], 0)
    wrong = copy.deepcopy(cap)
    wrong["inputs"]["b0_voltage_select_accepted"] = "false"
    save("reject-string-voltage-selector-result", wrong, None, {}, ["malformed-input"], 0)

    results = check_outputs(cases, probe)
    return {"schema": 1, "platform": "W890", "hardware_accessed": False,
            "original_elf_sha256": hashlib.sha256(elf.read_bytes()).hexdigest(),
            "method": "Each four-action sequence carries the simulated register 0x2b on both 0x80 pages across MC and independent VMin windows. The OCP window owns separate devices. All captures, including wrong-window input substitutions, run in one decoder process.",
            "scope": "The independent VMin original is stopped at its next edit. Its derived read address is from the original constructor. The motherboard oracle stubs preceding unrelated callbacks except when targeting the absent B0 voltage reply.",
            "instruction_anchors": instruction_windows(read),
            "legacy_quirk": ["w890_mc_apply_writes_base_0x80_refreshes_0xac", "w890_dialog_vmin_uses_base_address_80",
                            "w890_vrm1929_ocp2_retains_high_nibble", "w890_mc_apply_notice_precedes_unconfirmed_refresh",
                            "w890_b0_voltage_request_ignores_refused_page"],
            "original_constructor_runs": 1 + 2 * len(routes), "original_action_runs": sum(c["runs"] for c in cases),
            "simulated_captures": len(cases), "expected_rejections": sum(c["panel"] is None for c in cases),
            "witnesses": witnesses, "cases": results,
            "r6": "Follow the B0 voltage reply through the remainder of the original pre-OCP refresh and compare its page side effects with a later refused OCP select."}


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--elf", type=Path, required=True)
    p.add_argument("--probe", type=Path, required=True, help="r4-workstation-boundary-probe.cpp linked with octool_core")
    p.add_argument("--output", type=Path)
    p.add_argument("--check", type=Path)
    args = p.parse_args()
    if not __debug__:
        raise RuntimeError("Assertions must be enabled")
    result = investigate(args.elf, args.probe)
    serialized = (json.dumps(result, indent=2) + "\n").encode()
    if args.check and serialized != args.check.read_bytes():
        raise ValueError("W890 adversarial replay differs")
    if args.output:
        args.output.write_bytes(serialized)
    print(result["original_action_runs"], "original actions,", result["original_constructor_runs"],
          "constructors,", result["simulated_captures"], "public captures")

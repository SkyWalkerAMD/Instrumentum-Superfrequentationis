#!/usr/bin/env python3
"""Compare successive TR5 manual clock actions and restarted load-line writes with both panels."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
FIXTURES = HERE.parent / "fixtures"
A = runpy.run_path(str(HERE / "replay-r5-trx50-a.py"))
B = runpy.run_path(str(HERE / "replay-r5-trx50-b.py"))
decode = runpy.run_path(str(HERE / "check-r4-wrx90-adversarial.py"))["decode"]


def check(got, want, case):
    if got != want:
        raise AssertionError((case, got, want))


def load_capture(name):
    return json.loads((FIXTURES / name).read_bytes())


def panel_fields(probe, capture, expected_panel):
    error, panel, _, fields = decode(probe, capture)
    check((error, panel), (0, expected_panel), capture)
    return fields


def manual_session(native_image, pe, table, parse, fmt, probe, case, steps, internal=False):
    source = "windows" if pe else "linux"
    initial = {"edits": ["old CLK1", "old CLK0"], "scratch": [0x4d430001, 0x42430002],
               "initial_page": 2, "internal": internal}
    n = A["ManualPanel"](native_image, pe, table, parse, fmt, initial)
    rows = []
    calls = 0
    for index, spec in enumerate(steps):
        key = (case, source, index)
        capture = load_capture("board-tr5-manual-bclk.json")
        data = capture["inputs"]
        data.update(source=source, root_device_id=0x14a4, tr5_menu_flag=0, strap=spec.get("strap", 1),
                    d2_status=1 if internal else 128, initial_page=n.page, scratch=list(n.scratch),
                    fch={f"{reg:02x}": value for reg, value in n.mmio.items()},
                    refresh_after_apply=spec.get("later", False))
        data["pages"] = [{"page": i, "fd1": bank[0xf0], "fd0": bank[0xe0],
                          "fraction": int.from_bytes(bank[0xe4:0xe8], "little")} for i, bank in enumerate(n.pages)]
        if "edits" in spec:
            n.edits.update(zip(("d1_5", "d1_6"), spec["edits"]))
        data["edits"] = dict(n.edits)
        n.config = {**initial, **spec, "strap": data["strap"]}
        for name in ("refused", "refused_mmio_writes", "wait"):
            if name in spec:
                data[name] = spec[name]
        n.waiting = None
        n.trace.clear()
        n.updates.clear()
        n.mmio_writes.clear()
        n.fch.clear()
        apply = spec.get("apply", True)
        if apply:
            n.invoke(3)
            calls += 1
            returned = n.waiting is None
            check(n.updates, [], key)
            if returned and data["refresh_after_apply"]:
                n.invoke(0)
                calls += 1
        else:
            returned = None
            capture["action"] = "manual-bclk-refresh"
            n.invoke(0)
            calls += 1
        fields = panel_fields(probe, capture, "tr5_mb")
        values = {c: (raw, v, visible) for c, _, raw, v, visible in fields}
        check(int(values["selected_page"][1]), n.page, key)
        check([values[c][1] for c in ("d1_5", "d1_6")], list(n.edits.values()), key)
        check(values["d1_6"][2] == "1", not internal, key)
        check(values.get("clock_wait", [None])[0], n.waiting, key)
        check(values["pushButton_7"][1] if apply else "absent",
              ("Returned" if returned else "Waiting") if apply else "absent", key)
        check(any(c == "pushButton_7" for c, *_ in fields), apply, key)
        clocks = [event for event in n.trace if event[0] == "block"]
        check([(c, raw, val == "Accepted") for c, _, raw, val, _ in fields if c in ("write-fd1", "write-fd0")],
              [(phase, packet, ok) for _, phase, _, packet, ok in clocks], key)
        expected_scratch = [e[1:] for e in n.trace if e[0] == "pci_write"]
        check([[int(c[-1]), int(val, 16)] for c, _, _, val, _ in fields if c.startswith("scratch_write_")],
              expected_scratch, key)
        for reg, value, _ in n.mmio_writes:
            check(int(values[f"fch_{reg:02x}"][1], 16), n.mmio[reg], key)
        for i, (_, value, accepted) in enumerate(n.mmio_writes):
            f = values[f"fch_write_{i}"]
            check((int(f[0].split("=")[-1], 16), f[1]), (value, "Accepted" if accepted else "Rejected"), key)
        rows.append({"input": spec, "selected_page": n.page, "clock_packets": clocks, "scratch_writes": expected_scratch,
                     "scratch_after": list(n.scratch), "fch_write_count": len(n.mmio_writes),
                     "published": list(n.updates), "shown": list(n.edits.values()), "pending": n.waiting})
        if n.waiting:
            check(index, len(steps) - 1, "a stopped invocation is the last observation in its session")
    return {"case": case, "source": source, "calls": calls, "captures": len(rows), "steps": rows}


def manual(elf, images, probe):
    parse, fmt = A["QtDouble"](elf), A["NUMBER"]["QtGeneralNumber"](elf)
    result = []
    for pe, image in enumerate(images):
        table, _ = A["clock_table"](image, pe)
        def play(name, steps, internal=False):
            result.append(manual_session(image, pe, table, parse, fmt, probe, name, steps, internal))

        play("full-width scratch tag survives refused packet but blocks next scratch write", [
            {"edits": ["2622.5", "2622.5"], "refused": ["write-fd1/block", "write-fd0/block"]},
            {"edits": ["123.5", "157.25"], "later": True},
            {"apply": False, "wait": "refresh-fd0/e6"}])
        play("rejected selects and separately triggered refresh on two register pages", [
            {"edits": ["139.5", "177.25"], "refused": ["pre-fd1/select", "write-fd1/select", "write-fd0/select"]},
            {"apply": False, "refused": ["refresh-fd1/select"]},
            {"edits": ["121.125", ""], "strap": 0, "later": True},
            {"edits": ["127", "101.25"], "wait": "write-fd0/block"}])
        play("internal bitfield refusals survive a separate hidden clock read", [
            {"edits": ["151.9375", "previous hidden"], "refused_mmio_writes": [0, 2, 5, 7]},
            {"edits": ["95.8125", "previous hidden"], "refused_mmio_writes": [1, 3, 4, 6]},
            {"apply": False, "wait": "refresh-fd0/e7"}], True)
        for q in (2**31, -2**31, 2**35 - 2**31, 2**36 - 2**31, -2**35 - 2**31):
            x = 10000.0 / q
            steps = [{"edits": [format(k, ".17g"), "6.25e-7"], "later": True} for k in
                     (math.nextafter(x, -math.inf), x, math.nextafter(x, math.inf))]
            play("neighboring binary64 text at reciprocal " + str(q), steps)
    return result


def check_routes(images, probe):
    # These baseline menus are rerun to check which source can reach the session's
    # first button. They are counted separately from the new stateful trials.
    rows = []
    for case in A["menu_cases"](images[0]):
        route = case["inputs"]
        rows.append(("linux", route["board"], route["vendor"], {"tr5_bdf": route["tr5_bdf"],
                     "shimada": route["shimada"]}, case["manual_button_reachable"]))
    for case in A["windows_menu"](images[1])["cases"]:
        rows.append(("windows", case["dmi"], int(case["root_vendor"], 16),
                     {"root_device_id": int(case["root_device"], 16), "tr5_menu_flag": case["raw_global_dword"]},
                     case["first_branch"] == "tr5_mb"))
    for source, board, vendor, metadata, reached in rows:
        cap = load_capture("board-tr5-manual-bclk.json")
        cap.update(dmi_product=board, pci_vendor=vendor)
        cap["inputs"].update(metadata, source=source)
        error, panel, _, fields = decode(probe, cap)
        check(error == 0 and panel == "tr5_mb", reached, ("original menu", source, board))
        if not reached:
            check(any(control.startswith("write-fd") for control, *_ in fields), False, "unreachable clock write")
    return [{"source": src, "dmi": model, "vendor": vendor, **facts, "button_reachable": reached}
            for src, model, vendor, facts, reached in rows]


class TruncatedStatus(B["WritePanel"]):
    """Hold OBF before the first status that the finite capture does not supply."""
    def __init__(self, fixture, constants, config, fixed_wait, statuses, limit, mode):
        super().__init__(fixture, constants, config, fixed_wait, statuses, limit)
        self.available = {key: len(values) for key, values in statuses.items()}
        self.initial_mode = mode

    def input_byte(self, pc, port):
        key = (self.lane, self.operation)
        if (self.window_initialized and self.phase == "edit fields" and pc == B["OUTPUT_READY"] and port == 0x66 and
                key in self.available and self.status_reads[key] == self.available[key]):
            self.wait = key
        return super().input_byte(pc, port)

    def enter(self, symbol, *args, **kwargs):
        if symbol == "tr5_mb2::qt_static_metacall" and kwargs.get("slot") == 2:
            self.memory[4, 0] = self.initial_mode
        return super().enter(symbol, *args, **kwargs)


def loadline(elf, probe):
    fixture, constants, _ = B["source"](elf)
    sample = B["FULL"]["SAMPLE"]
    ready_on_51 = [0x1f] * 50 + [0x9f]
    # Two restarts of the same word, independent returns on either channel, and
    # captures that end before the first or after the last observed completion.
    trials = [
        ("two word restarts then missing status", {(1, "word-status"): 2 * ready_on_51}),
        ("two word restarts then ready", {(1, "word-status"): 2 * ready_on_51 + [0x8f]}),
        ("first page restarts then second word restarts", {(0, "page-status"): ready_on_51 + [128],
                                                         (1, "word-status"): ready_on_51 + [0, 0]}),
        ("second word not yet acknowledged after first accepted", {(1, "word-status"): []}),
        ("52 busy replies complete without reissuing", {(0, "word-status"): [0x7f] * 52}),
        ("first page ends before any word", {(0, "page-status"): [0] * 50}),
    ]
    rows = []
    for alternate in (False, True):
        for i, (name, statuses) in enumerate(trials):
            d2 = (i % 2) == int(alternate)
            refused = (1,) if i % 2 == 0 else (0,)
            mode = (0x5a, 0xff, 0xa5)[i % 3]
            config = {**sample, "fields": {0x1c0: "4", 0x1c8: "7"}, "loadline_words": list(B["INITIAL_WORDS"]),
                      "alt_vrm": alternate, "d2_present": d2, "reject": refused}
            n = TruncatedStatus(fixture, constants, config, None, statuses, 3, mode)
            n.click()
            capture = load_capture("board-trx50-loadline-write-wait.json")
            v = capture["inputs"]
            v.pop("write_wait")
            v.update(probe_status=0 if alternate else 1, initial_ec_mode=mode, ec_selector0=sample["selectors"][0],
                     ec_selectors={str(k): group for k, group in enumerate(sample["selectors"]) if k},
                     smb_22=dict(zip(("1", "2"), sample["sideband"])),
                     enable_ec=dict(zip(("58", "5c", "59", "5d"), sample["initial"])), write_statuses={})
            for (lane, phase), status in statuses.items():
                v["write_statuses"].setdefault(str(lane), {})[phase.split("-")[0]] = status
            v["full_refresh"]["responds_at_d2"] = d2
            v["full_refresh"]["prior_display"] = {k: str(x).lower() if isinstance(x, bool) else x
                                                  for k, x in n.before.items()}
            for lane in range(2):
                v["devices"][lane]["accepts_write"] = lane not in refused
            f = panel_fields(probe, capture, "tr5_mb2")
            by_name = {label: v for _, label, _, v, _ in f}
            check(by_name["Submitted write frames"].split(), [phase for _, phase in n.frames], name)
            check("Applied!" in by_name.values(), n.mode_at_notice is not None, name)
            check(int(by_name["EC mode" if n.mode_at_notice is None else "EC mode at dialog"]),
                  n.memory[4, 0] if n.mode_at_notice is None else n.mode_at_notice, name)
            eligible = {c: (v, flag) for c, _, _, v, flag in f if c in n.before}
            for control, offset in zip(B["FULL"]["NAMES"], B["FULL"]["OFFSETS"]):
                value = n.values[offset]
                if isinstance(value, bool):
                    value = str(value).lower()
                check(eligible[control], (value, "0" if control == "d1_6" and not d2 else "1"), (name, control))
            for lane, word in enumerate(config["loadline_words"]):
                if n.mode_at_notice is None:
                    check(int(by_name[f"VCore{lane} stored word"]), word, name)
                else:
                    label = ("label_20", "label_27")[lane]
                    raw, = [raw for c, _, raw, _, _ in f if c == label]
                    check(int(raw.split("=")[1], 16), word, name)
            rows.append({"case": name, "addresses": list(n.addresses), "d2": d2, "ec_mode_at_input": mode,
                         "mode_at_dialog": n.mode_at_notice, "observed_frame_sequence": n.frames,
                         "device_words": config["loadline_words"], "published": [c for c, _ in n.updates]})
    return rows


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--elf", required=True, type=Path)
    p.add_argument("--pe", required=True, type=Path)
    p.add_argument("--probe", required=True, type=Path, help="r3-boundary-probe linked to current octool_core")
    p.add_argument("--output", type=Path)
    p.add_argument("--check", type=Path)
    args = p.parse_args()
    images = [A["Image"](args.elf, A["SHARED"]["ELF_SHA"]), A["Image"](args.pe, A["SHARED"]["PE_SHA"])]
    runs = manual(args.elf, images, args.probe)
    ll = loadline(args.elf, args.probe)
    routes = check_routes(images, args.probe)
    count = sum(r["captures"] for r in runs) + len(ll) + len(routes)
    report = {"schema": 1, "platform": "TRX50", "hardware_accessed": False,
              "source_sha256": {"linux": A["SHARED"]["ELF_SHA"], "windows": A["SHARED"]["PE_SHA"]},
              "instruction_anchors": {
                  name: [{"rva": hex(rva), "bytes": image.read(base + rva, 12).hex()} for rva in rvas]
                  for name, base, image, rvas in (
                      ("linux", 0, images[0], (0x9c6140, 0x9c63d0, 0x232310, 0x9cf6d0, 0x3ad739, 0x3a49c5)),
                      ("windows", A["PE_BASE"], images[1], (0xce09a0, 0xce1390, 0x1d9e40, 0x28f620, 0x56c50)))},
              "manual": runs, "loadline": ll, "routing_preconditions": routes,
              "manual_sessions": len(runs), "loadline_captures": len(ll), "baseline_menu_replays": len(routes),
              "public_captures": count, "original_manual_slot_calls": sum(r["calls"] for r in runs),
              "original_loadline_button_calls": len(ll), "legacy_quirk": list(A["QUIRKS"]) + [B["QUIRK"]],
              "boundaries": "Clock packet, scratch and display comparisons use original Qt slots with simulated registers. Each successive call starts from the previous original device state. The two load-line layouts use simulated EC bytes with actual original command reissues. Windows input conversion uses the original Linux Qt5 boundary shared by the baseline.",
              "r6": "Follow the first voltage read after both tr5_mb clock setters and trace the actual selected 0x28 page when the load-line page command is refused."}
    data = (json.dumps(report, indent=2, allow_nan=False) + "\n").encode()
    if args.output:
        args.output.write_bytes(data)
    if args.check:
        check(args.check.read_bytes(), data, str(args.check))
    print(f"{count} public captures, {report['original_manual_slot_calls']} original manual slots, "
          f"{len(ll)} original load-line buttons, SHA-256 {hashlib.sha256(data).hexdigest()}")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Compare WRX90E's panel decoder with the original ELF and the 1405 MBEC bytecode."""
import argparse
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import subprocess


HERE = Path(__file__).resolve().parent
FIXTURES = HERE.parent / "fixtures"
HOST = runpy.run_path(str(HERE / "replay-tr5-first-apply-fields.py"))
PROBES = runpy.run_path(str(HERE / "replay-r4-wrx90-constructor-probes.py"))
TMC = runpy.run_path(str(HERE / "replay-r4-wrx90-tmc-firmware.py"))


def require(condition, explanation):
    if not condition:
        raise AssertionError(explanation)


def decode(probe, capture, mode="board"):
    result = subprocess.run([str(probe), mode], input=json.dumps(capture), text=True,
                            capture_output=True, check=True).stdout.splitlines()
    if mode == "grid":
        return result[0].split("\t")
    err, panel = result[0].split("\t")
    return int(err), panel, list(map(int, result[1].split())), [line.split("\t") for line in result[2:]]


def input_fixture(name):
    return json.loads((FIXTURES / name).read_bytes())


def host_inputs(elf):
    source = HOST["load"](elf)
    words = {}
    for text in ("2400", "412000", "46125", ""):
        original = HOST["FirstApply"](source, {"lineEdit_17": text}, False, HOST["DEFAULT_INITIAL"], True).replay()
        writes = [(a, d) for op, a, bank, d in original["writes"] if op == "EC" and bank == 3]
        require(not writes if not text else [r for r, _ in writes] == [0x6e, 0x6f], "original TMC order")
        require(original["notice"] == ["Write", "Applied!"] and original["all_rail_displays"][7] == 2400,
                "original panel did not leave the fixed TMC display")
        words[text] = None if not writes else writes[0][1] << 8 | writes[1][1]
    require(words["2400"] == words["412000"] == 0x180, "expected host conversion collision")
    return words


def firmware_case(code, probe, words, text, high, low, bounds, active, queued, pending, flags,
                  calls, initial=0x017b, independent_grid=False):
    capture = input_fixture("board-wrx90e-tmc-firmware-1405.json")
    inputs = capture["inputs"]
    inputs["ec_tmc"] = list(initial.to_bytes(2, "big"))
    inputs["edits"]["lineEdit_17"] = text
    inputs["reject_tmc_writes"] = [reg for reg, accept in ((0x6e, high), (0x6f, low)) if not accept]
    inputs["tmc_firmware_1405"] = dict(lower_word=bounds[0], upper_word=bounds[1], active_word=active,
                                       queued_word=queued, pending_mask=pending, service_flags=flags,
                                       slot5_service_calls=calls)
    if independent_grid:
        inputs["tmc_grid_bytes"] = [0xde, 0xad]
    cpu = TMC["Mcs51"](code)
    for address, word in ((0xf76e, initial), (0x1052, active), (0xfded, queued),
                          (0xf7ae, bounds[0]), (0xf78e, bounds[1])):
        cpu.put(address, word)
    cpu.xram[0xfdf3], cpu.xram[0xf4d0] = pending, flags
    cpu.transaction(0xff, 3)
    request = words[text]
    if request is not None:
        if high:
            cpu.transaction(0x6e, request >> 8)
        if low:
            cpu.transaction(0x6f, request & 255)
    for _ in range(calls):
        cpu.run(0x2033)
    actual = (cpu.word(0x1052), cpu.word(0xfded), cpu.xram[0xfdf3], cpu.xram[0xf4d0])
    readback = cpu.transaction(0x6e) << 8 | cpu.transaction(0x6f)
    err, panel, state, fields = decode(probe, capture)
    require(err == 0 and panel == "tr5_mb2", f"capture rejected: {inputs}")
    require(state[0] == 1 and state[1] == bool(text) and state[-1] == readback, (inputs, state, readback))
    if text:
        require(state[2:6] == [high, low, initial, request], (inputs, state))
    firmware = {r[0].split(".")[-1]: int(r[3], 16) for r in fields if
                r[0] in ("tmc_firmware_1405.active", "tmc_firmware_1405.queued",
                         "tmc_firmware_1405.pending", "tmc_firmware_1405.flags")}
    require(tuple(firmware[k] for k in ("active", "queued", "pending", "flags")) == actual,
            (inputs, firmware, actual))
    require(any(f[0] == "label_35" and f[3] == "2400" for f in fields), "TMC panel label")
    require(any(f[0] == "pushButton" and f[3] == "Applied!" for f in fields), "legacy notice")
    expected_grid = 0xdead if independent_grid else readback
    require(decode(probe, capture, "grid") ==
            ["0", "1", f"0x{expected_grid >> 8:02X}", f"0x{expected_grid & 255:02X}"], "grid")
    return {"input": text, "byte_writes_accepted": [high, low], "initial": initial,
            "bounds": bounds, "before": [active, queued, pending, flags], "service_calls": calls,
            "readback": readback, "after": actual, "grid": expected_grid}


def firmware_checks(code, probe, words):
    rows = []
    for text, high, low in itertools.product(("2400", "412000", "46125"), (False, True), (False, True)):
        # At the low commit, the high byte may still be the old 0x01, while the
        # attempted high byte for 46125 is 0x1c. Make the two words select different limits.
        request = words[text]
        combined = (request & 0xff00 if high else 0x100) | (request & 255)
        for bounds, active, pending, calls in [
            ([combined, combined], combined - 9, 0, 1),
            ([combined + 1, 0xffff], 0x3333, 0x20, 1),
            ([0, 0xffff], combined, 0x23, 0),
            ([0x9000, 0x1000], 0x4545, 0, 0),
        ]:
            rows.append(firmware_case(code, probe, words, text, high, low, bounds, active, 0x3335,
                                      pending, 0x90, calls, independent_grid=not high and low))
    for a, q, mask, flags, calls in [
        (0, 0xffff, 0x20, 0, 1), (0xffff, 0, 0x20, 0xff, 1), (0x8001, 0x7fff, 0x20, 0x80, 1),
        (0x7fff, 0x8001, 0x20, 0x93, 1), (0xfffe, 0xffff, 0x20, 0xff, 2),
        (0x101, 0xf8, 0x20, 0x11, 2), (0x5a, 0x5a, 0x20, 0x12, 2), (0, 0xffff, 0, 0x13, 3),
    ]:
        rows.append(firmware_case(code, probe, words, "", False, False, [0, 65535], a, q, mask, flags, calls))
    return rows


def constructor_case(original, probe, statuses, c0_bytes, reject):
    machine = PROBES["Constructor"](original, statuses, c0_bytes=c0_bytes, reject=reject)
    machine.run(PROBES["CTOR"], instruction_limit=20000)
    prior = PROBES["PAGES"]
    capture = input_fixture("board-wrx90e-constructor-probes.json")
    pages = [{"page": p, "c0": list(words[0xc0].to_bytes(2, "little")[:c0_bytes]),
              "c2": words[0xc2], "fd1": [], "fd0": []} for p, words in prior.items()]
    names = {0xfd: "step-page", 0xc0: "step-c0", 0xc2: "step-c2"}
    capture["inputs"] = {"probe_statuses": statuses, "clock_generator": {
        "initial_page": 1, "pages": pages, "reject_writes": [names[k] for k in reject]}}
    err, _, _, fields = decode(probe, capture)
    require(not err, (capture, fields))
    sequence = []
    for control, label, raw, display, visible in fields:
        if control == "is_device_ecsmb" and "reg=0x28" in raw:
            sequence.append("probe_" + label.rsplit("0x", 1)[1])
        elif control == "D2" and label == "step-page":
            sequence.append("step_size")
        elif visible == "0":
            sequence.append("hide " + control)
        elif label == "Refresh":
            sequence.append("refresh")
    require(sequence == machine.sequence, (capture, sequence, machine.sequence))
    for observed in machine.probes:
        address = observed["address"]
        actual = [(f[2], f[3]) for f in fields if f[0] == "is_device_ecsmb" and f[1] == f"Probe 0x{address:02x}"]
        expected = [(f"EC[bank=0x{bank:02x} reg=0x{reg:02x}]=0x{val:02x}", "Write requested")
                    for bank, reg, val in observed["writes"]]
        status = observed["status"]
        expected.append(("EC[bank=0x00 reg=0x01]" + ("" if status is None else f"=0x{status:02x}"),
                         "No returned byte" if status is None else ("Absent" if status & 31 else "Present")))
        require(actual == expected, (capture, actual, expected))
    for event in machine.smb:
        if event[0].startswith("write "):
            _, page, requested, accepted = event
            reg = int(event[0].split()[1], 16)
            found = [f for f in fields if f[1] == names[reg]]
            require(len(found) == 1 and f"page=0x{page:02x}" in found[0][2] and
                    f"request=0x{requested:04x}" in found[0][2] and
                    found[0][3].startswith("Accepted" if accepted else "Rejected") and
                    found[0][3].endswith(f"0x{machine.pages[page][reg]:04x}"), "step write diverged")
    word_writes = [f for f in fields if f[1] in ("step-c0", "step-c2")]
    require(len(word_writes) == sum(e[0].startswith("write ") for e in machine.smb), "premature step writes")
    return {"status_prefix": statuses, "c0_bytes": c0_bytes, "reject": reject,
            "ordered_calls": sequence, "pending": machine.pending, "smb": machine.smb}


def report(args):
    probe = args.probe.resolve()
    read = PROBES["READ_ELF"](args.elf)
    original = PROBES["fixture"](read)
    code = TMC["firmware"](args.capsule)[0]
    host = host_inputs(args.elf)
    fw = firmware_checks(code, probe, host)
    constructors = []
    for statuses in ([], [0x1f], [0x1f, 0xe0], [0x81, 0xff]):
        constructors.append(constructor_case(original, probe, statuses, 2, []))
    for statuses, length, rejects in itertools.product(([0x60], [0x60, 0xff], [0xe0, 0x20]),
                                                      (0, 1, 2), ([], [0xfd], [0xc0], [0xfd, 0xc2])):
        constructors.append(constructor_case(original, probe, statuses, length, rejects))
    negatives = []
    for name, board, dmi, vendor, peers in (
        ("TRX50 rejects WRX90E firmware", "trx50", "TRX50-SAGE", 0x1022, False),
        ("WRX90E name on TRX50 DMI", "wrx90e", "TRX50-SAGE", 0x1022, False),
        ("Intel PCI with WRX90E string", "wrx90e", "WRX90E-SAGE SE", 0x8086, False),
        ("uncaptured state of pending peer", "wrx90e", "WRX90E-SAGE SE", 0x1022, True),
    ):
        capture = input_fixture("board-wrx90e-tmc-firmware-1405.json")
        capture.update(board=board, dmi_product=dmi, pci_vendor=vendor)
        if peers:
            capture["inputs"]["tmc_firmware_1405"]["pending_mask"] = 0x21
        error, _, state, fields = decode(probe, capture)
        require(error < 0 and not fields and not state[0], f"failed capture still published: {name}")
        negatives.append(name)
    return {"platform": "WRX90E", "hardware_accessed": False,
            "elf_sha256": hashlib.sha256(args.elf.read_bytes()).hexdigest(), "capsule_sha256": TMC["CAP_SHA"],
            "mbec_sha256": TMC["MBEC_SHA"], "mbec_common_sha256": TMC["COMMON_SHA"],
            "tools": ["analysis/tools/r3-boundary-probe.cpp linked with octool_core",
                      "check-r4-wrx90-adversarial.py --elf ORIGINAL_ELF --capsule WRX90E_1405_CAP --probe R3_BOUNDARY_PROBE --check docs/validation/r4-wrx90-adversarial.json"],
            "scope": "Native panel request words feed the MBEC 8051 common-code interpreter. Each input is compared with the C++ fixture decoder. Byte rejection is injected by withholding that EC write. The constructor stops at its first call to refresh.",
            "legacy_quirk": [{"rva": "0x9ce3e0", "behavior": "Host Apply notice and fixed 2400 label survive mixed or rejected TMC writes."},
                             {"rva": "0x3a3d25", "behavior": "A returned zero low-five-bit status is present, including an unset completion bit."},
                             {"rva": "0x3a50d5", "behavior": "Rejected FD step selection sends the C0/C2 writes to the prior device page."}],
            "firmware_anchors": {hex(addr): code[addr:addr + 8].hex() for addr in
                                 (0x8857, 0x8946, 0x898a, 0xa722, 0x2033, 0x20e4)},
            "counts": {"original_host_apply": len(host), "mbec_and_cpp": len(fw),
                       "elf_constructor_and_cpp": len(constructors), "cpp_only_routing": len(negatives)},
            "host_requested_words": host, "firmware_cases": fw, "constructors": constructors,
            "negative_captures": negatives,
            "r5": "Follow the 1405 slot-5 active word at XRAM 0x1052 through the later consumer and calibration. The eight-count service step and host input aliases do not supply a physical unit or elapsed time."}


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--elf", type=Path, required=True)
    p.add_argument("--capsule", type=Path, required=True)
    p.add_argument("--probe", type=Path, required=True)
    p.add_argument("--output", type=Path)
    p.add_argument("--check", type=Path)
    args = p.parse_args()
    result = report(args)
    payload = (json.dumps(result, indent=2) + "\n").encode()
    if args.check:
        require(json.loads(args.check.read_bytes()) == json.loads(payload), "adversarial evidence differs")
    if args.output:
        args.output.write_bytes(payload)
    print(json.dumps(result["counts"]))

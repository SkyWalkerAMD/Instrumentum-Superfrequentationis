#!/usr/bin/env python3
"""Independently challenge W790's two Apply slots at their simulated bus boundaries."""
import argparse
import json
from pathlib import Path
import runpy
import struct
import subprocess

from unicorn import x86_const as x86


HERE = Path(__file__).resolve().parent
ocp = runpy.run_path(str(HERE / "replay-r4-w790-faon-ehv-ocp.py"))
rails = runpy.run_path(str(HERE / "replay-r4-w790-rail-apply.py"))
require = ocp["require"]
OCP_CALLERS = (0x3b87a5, 0x3b8818, 0x3b86df, 0x3b8732)


class RejectedPage(ocp["OcpPanel"]):
    """The simulated bus can discard a page select independently of its following transfer."""
    def __init__(self, elf, qt, initial_page, accepts):
        super().__init__(elf, qt)
        self.page = initial_page
        self.select_accepts = accepts
        self.observed_selects = []

    def bus(self, cpu, pc, *rest):
        if pc == ocp["SELECT"]:
            caller, = struct.unpack("<Q", cpu.mem_read(cpu.reg_read(x86.UC_X86_REG_RSP), 8))
            if caller in OCP_CALLERS:
                slot = OCP_CALLERS.index(caller)
                requested = cpu.reg_read(x86.UC_X86_REG_DL)
                require(slot == len(self.observed_selects) and requested == slot % 2,
                        "OCP helper changed slot or selected the wrong page")
                self.observed_selects.append(requested)
                if not self.select_accepts[slot]:
                    self.events.append(("ignored_select", requested, self.page))
                    return
        super().bus(cpu, pc, *rest)


def page_faults(elf, qt):
    rows = []
    for initial in (0, 1):
        for mask in range(16):
            accepted = [bool(mask & (1 << i)) for i in range(4)]
            panel = RejectedPage(elf, qt, initial, accepted)
            panel.edits = {0x198: "123", 0x1a0: "456"}
            panel.invoke(2)
            # The two normal load-line reads select pages 0 then 1 after the dialog,
            # before the OCP readers try their own selects.
            page = initial
            words = list(ocp["INITIAL"])
            labels = []
            expected = []
            for i, accept in enumerate(accepted):
                if i == 2:
                    page = 1
                if accept:
                    page = i % 2
                if i < 2:
                    words[page] = (123, 456)[i]
                    expected.append(("write_ocp", page, words[page]))
                else:
                    expected.append(("read_ocp", page, words[page]))
                    labels.append(words[page] & 0xfff)
            transfers = [op for op in panel.events if op[0] in ("write_ocp", "read_ocp")]
            require(panel.observed_selects == [0, 1, 0, 1] and transfers == expected
                    and panel.display() == labels and panel.ocp == words, "stale-page transfer differs")
            ordered = [op[0] for op in panel.events if op[0] in ("information", "read_ocp", "write_ocp")]
            require(ordered == ["write_ocp", "write_ocp", "information", "read_ocp", "read_ocp"],
                    "original Apply notice or OCP transfer order differs")
            rows.append({"initial_page": initial, "accepts_mask": mask,
                         "actual_pages": [op[1] for op in transfers], "labels": labels})
    return rows


def mixed_loadline(elf, qt):
    rows = []
    for length in (0, 1, 9, 10, 11, 12, 13, 14, 15, 19, 20, 21):
        panel = ocp["OcpPanel"](elf, qt, block=bytes(range(length)))
        panel.edits = {0x188: "4", 0x190: "7", 0x198: "701", 0x1a0: "802"}
        panel.invoke(2)
        operations = [op for op in panel.events if op[0] in ("write_word", "write_ocp", "information")]
        if length < 14:
            require(panel.fault == (max(10, length), length) and not operations and not panel.widgets,
                    "a short F2 reply leaked into following writes or refresh")
        else:
            require(panel.fault is None and [op[1] for op in operations[:-1]] == [0, 0, 0, 1]
                    and [op[0] for op in operations] == ["write_word", "write_word", "write_ocp", "write_ocp",
                                                         "information"]
                    and panel.display() == [701, 802], "LL and OCP writes used the same page convention")
        rows.append({"f2_return_length": length, "first_missing_index": panel.fault[0] if panel.fault else None,
                     "issued_word_writes": len([op for op in operations if op[0] != "information"]),
                     "dialog_shown": bool(operations)})
    return rows


def two_resubmissions(elf, word, write, final_ready):
    commands = ocp["ll"]["legacy"]
    entry = (ocp["WRITE"] if write else ocp["READ"]) if word else commands["EC_WRITE" if write else "EC_READ"]
    size = (0x1a1 if write else 0xfe) if word else (0x189 if write else 0xcf)
    machine = ocp["Replay"]()
    machine.put(entry, elf.read(entry, size))
    machine.put(0x4b15c0, elf.read(0x4b15c0, 16))
    data = ocp["ll"]["DATA"]
    machine.put(data, bytes(4096))
    machine.put(0x1c70b60, ocp["u64"](data + 0x80))
    cpu = machine.cpu
    cpu.mem_write(data + 0x80, ocp["u64"](data + 0x140))
    cpu.mem_write(data + 0x170, ocp["u64"](data + 0x300))
    cpu.mem_write(data + 0x338, b"\x01")
    cpu.mem_write(data + 0x343, b"\n")
    polls = ([0x7f] * 50 + [0xff]) * 2 + ([0x81] if final_ready else [0x7f] * 52)
    expected_registers = [] if write else ([4, 5] if word else [4])
    statuses = iter(polls)
    sent = []
    received = []
    delays = []

    def ram(uc, pc, *_):
        require(uc.reg_read(x86.UC_X86_REG_DL) == 0, "unexpected EC bank")
        reg = uc.reg_read(x86.UC_X86_REG_SIL)
        if pc == ocp["EC_WRITE"]:
            sent.append((reg, uc.reg_read(x86.UC_X86_REG_CL)))
        else:
            received.append(reg)
            value = next(statuses) if reg == 1 else {4: 0xf8, 5: 0xb2}[reg]
            uc.reg_write(x86.UC_X86_REG_EAX, value)

    machine.hook(ocp["EC_READ"], ram)
    machine.hook(ocp["EC_WRITE"], ram)
    machine.hook(ocp["DELAY"], lambda uc, *_: delays.append(uc.reg_read(x86.UC_X86_REG_EDI)))
    for function in (0x14bf50, 0x14cc30, 0x14d310, 0x14d0d0):
        machine.hook(function, lambda uc, *_: uc.reg_write(x86.UC_X86_REG_RAX, data + 0x80))
    addr, cmd = (0xbc, 0x46) if word else (0x22, 3)
    cpu.reg_write(x86.UC_X86_REG_EDI, addr)
    cpu.reg_write(x86.UC_X86_REG_ESI, cmd)
    cpu.reg_write(x86.UC_X86_REG_EDX, 0x3286)
    # The base harness bounds an ordinary single request at 3,000 instructions.
    # Two full reissues execute the logging and polling loops three times.
    stack = commands["STACK"] + 0xfc8
    cpu.reg_write(x86.UC_X86_REG_RSP, stack)
    cpu.mem_write(stack, ocp["u64"](commands["STOP"]))
    cpu.emu_start(entry, commands["STOP"], count=18000)
    require(cpu.reg_read(x86.UC_X86_REG_RIP) == commands["STOP"], "EC helper did not return")
    mode = (8 if write else 9) if word else (6 if write else 7)
    output = [(4, 0x86)] if write else []
    if write and word:
        output.append((5, 0x32))
    request = [(2, addr), (3, cmd), *output, (0, mode)]
    require(sent == request * 3 and received == [1] * len(polls) + expected_registers,
            "double retry did not issue the same request or retrieve the original result bytes")
    require(delays == [100] * (100 if final_ready else 151), "unexpected delay count")
    value = None if write else cpu.reg_read(x86.UC_X86_REG_EAX)
    require(write or value == (0xb2f8 if word else 0xf8), "unexpected data after two retries")
    return {"width_bytes": 2 if word else 1, "direction": "write" if write else "read",
            "last_status_ready": final_ready, "submissions": 3, "samples": len(polls),
            "delays": len(delays), "returned": value}


def rail_variants(elf, pe, qt):
    rows = []
    # Different lanes cross different boundaries, and a write may be skipped or discarded.
    for edits in (("2101", "1809", ""), ("", "2331", "1809"), ("3371", "", "2301"),
                  ("2147483648", "4294967295", "4294967296"), ("", "", "")):
        for mask in (0, 3, 5, 7):
            accepts = tuple(bool(mask & (1 << i)) for i in range(3))
            row = rails["run_case"](elf, pe, qt, "mixed_lanes", edits, accepts)
            rows.append({"edits": edits, "accepts_mask": mask,
                         **{build: row[build] for build in ("linux", "windows")}})
    return rows


def capture_fixture(name):
    return json.loads((HERE.parent / "fixtures" / name).read_bytes())


def core_fields(probe, capture, valid=True):
    out = subprocess.run([str(probe)], input=json.dumps(capture).encode("utf-8"), capture_output=True,
                         check=True).stdout.decode("utf-8").splitlines()
    code, panel = out[0].split("\t")
    if not valid:
        require(int(code) < 0 and len(out) == 1, "impossible capture silently accepted or left stale rows")
        return []
    require(int(code) == 0 and panel == "w790_mb", f"capture rejected: {out[0]}")
    return [line.split("\t") for line in out[1:]]


def compare_core(probe, original):
    for case in original["rejected_select"]:
        c = capture_fixture("board-w790-faon-ehv-ocp-apply.json")
        c["inputs"]["edits"] = {"lineEdit_22": "123", "lineEdit_23": "456"}
        d = c["inputs"]["device"]
        accepts = [bool(case["accepts_mask"] & (1 << i)) for i in range(4)]
        d.update(page_words=list(ocp["INITIAL"]), initial_page=case["initial_page"],
                 accepts_faon_word=True, accepts_ehv_word=True,
                 write_page_select_accepts=accepts[:2], read_page_select_accepts=accepts[2:])
        fields = core_fields(probe, c)
        require(len(fields) == 5 and fields[2][:4] == ["pushButton_2", "Write", "", "Applied!"],
                "discarded select changed the second Apply notice")
        transfers = fields[:2] + fields[-2:]
        for actual, physical_page in zip(transfers, case["actual_pages"]):
            require(f"0xbc/page{physical_page}[0x46]" in actual[2], "requested and actual OCP page conflated")
        require([int(row[3]) for row in fields[-2:]] == case["labels"],
                "display after a discarded OCP select disagrees with the original slot")
    c = capture_fixture("board-w790-faon-ehv-ocp-apply.json")
    c["inputs"]["device"]["write_page_select_accepts"] = [False, True]
    core_fields(probe, c, valid=False)

    rail_count = 0
    for case in original["rail_edits"]:
        for build in ("linux", "windows"):
            c = capture_fixture("board-w790-rails-apply.json")
            inputs = c["inputs"]
            inputs["source_build"] = build + "-1506"
            inputs["edits"] = dict(zip(("lineEdit_6", "lineEdit_7", "lineEdit_8"), case["edits"]))
            device = inputs["device"]
            device["accepts_writes"] = [bool(case["accepts_mask"] & (1 << i)) for i in range(3)]
            for read, byte in zip(device["reads"], rails["INITIAL"]):
                read["value"] = byte
            fields = core_fields(probe, c)
            expected = case[build]
            writes = expected["register_bytes_requested"]
            require(len(fields) == len(writes) + 4 and fields[-4][:4] == ["pushButton", "Write", "", "Applied!"],
                    "wrong number or timing of rail Apply writes")
            for (register, byte), actual in zip(writes, fields):
                require(actual[2] == f"SMB[0x22 cmd=0x{register:02x}]=0x{byte:02x}", "mismatched rail request")
            require([int(f[2]) for f in fields[-3:]] == expected["readback_bytes"]
                    and [int(f[3]) for f in fields[-3:]] == expected["display_values"],
                    "core and original rail readback differ")
            rail_count += 1

    for case in original["repeated_ec_retries"]:
        polls = ([0x7f] * 50 + [0xff]) * 2 + ([0x81] if case["last_status_ready"] else [0x7f] * 52)
        read = case["direction"] == "read"
        if case["width_bytes"] == 2:
            c = capture_fixture("board-w790-faon-ehv-ocp-apply.json")
            d = c["inputs"]["device"]
            if read:
                d["readbacks"] = [{"status_reads": polls, "data_bytes": [0xf8, 0xb2]}, None]
            else:
                d["write_status_reads"] = [polls, None]
            fields = core_fields(probe, c)
            require(fields[-2][3] == str((case["returned"] & 0xfff) if read else 3071),
                    "wrong OCP label after a late second retry")
        else:
            c = capture_fixture("board-w790-rails-apply.json")
            trace = {"status": polls}
            if read:
                trace["data_reg4"] = case["returned"]
            d = c["inputs"]["device"]
            d["ec_polling"] = {"read": [None, None, None], "write": [None, None, None]}
            d["ec_polling"][case["direction"]][0] = trace
            fields = core_fields(probe, c)
            row = next(f for f in fields if f[1].endswith(" poll"))
            require(row[2] == f"requests=3 status_reads={case['samples']} sleep_calls_100={case['delays']}"
                    and row[3] == ("Ready" if case["last_status_ready"] else "Status timed out"),
                    "byte helper and simulated retry count differ")
            if read:
                require(int(fields[-3][2]) == case["returned"], "byte returned after retry was discarded")
        polls.pop()
        core_fields(probe, c, valid=False)

    for i, edit in enumerate(("lineEdit_6", "lineEdit_7", "lineEdit_8")):
        c = capture_fixture("board-w790-rails-apply.json")
        c["inputs"]["edits"][edit] = ""
        polling = {"read": [None, None, None], "write": [None, None, None]}
        polling["write"][i] = {"status": [0xff]}
        c["inputs"]["device"]["ec_polling"] = polling
        core_fields(probe, c, valid=False)
    return {"platform": "W790", "hardware_accessed": False,
            "adapter": "analysis/tools/board-boundary-probe.cpp linked against the shared C++ core",
            "command": "python -B analysis/tools/check-r4-w790-adversarial.py --elf ORIGINAL_ELF "
                       "--windows ORIGINAL_PE --check docs/validation/r4-w790-adversarial.json --probe CORE_PROBE",
            "rejected_select_matrix": len(original["rejected_select"]), "missing_initial_page_rejected": 1,
            "rail_panel_comparisons": rail_count, "complete_repeated_retries": 8,
            "truncated_repeated_retries_rejected": 8, "empty_edit_with_impossible_write_poll_rejected": 3,
            "shared_core_captures": len(original["rejected_select"]) + 1 + rail_count + 8 + 8 + 3}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--windows", type=Path, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--check", type=Path)
    parser.add_argument("--probe", type=Path, help="also compare shared-core output with the replays")
    parser.add_argument("--probe-output", type=Path, help="write the independent C++ comparison totals")
    args = parser.parse_args()
    elf = ocp["Image"](args.elf, ocp["base"]["ELF_SHA"])
    pe = ocp["Image"](args.windows, ocp["base"]["PE_SHA"])
    qt = rails["OriginalQt"](args.elf)
    pages = page_faults(elf, qt)
    truncated = mixed_loadline(elf, qt)
    retry = [two_resubmissions(elf, word, write, ready) for word in (False, True)
             for write in (False, True) for ready in (False, True)]
    rail_rows = rail_variants(elf, pe, qt)
    anchors = []
    for caller in OCP_CALLERS:
        site = caller - 5
        code = elf.read(site, 5)
        require(code[0] == 0xe8 and caller + struct.unpack("<i", code[1:])[0] == ocp["SELECT"],
                "unexpected OCP select instruction")
        anchors.append({"call_rva": hex(site), "bytes": code.hex(), "target_rva": hex(ocp["SELECT"])})
    report = {
        "schema": 1, "platform": "W790", "hardware_accessed": False,
        "command": "python -B analysis/tools/check-r4-w790-adversarial.py --elf ORIGINAL_ELF "
                   "--windows ORIGINAL_PE --check docs/validation/r4-w790-adversarial.json",
        "source_sha256": {"elf": ocp["base"]["ELF_SHA"], "windows": ocp["base"]["PE_SHA"]},
        "scope": "Original x86 instructions with memory-backed EC and Qt hooks. The Windows rail slot "
                 "uses the pinned Linux Qt decimal parser at the imported Qt boundary. F2 sizes are injected "
                 "at the vector interface. Page selection and acceptance of word writes are independent inputs.",
        "ocp_selector_anchors": anchors,
        "counts": {"ocp_page_selects": len(pages), "mixed_ll_ocp": len(truncated), "repeated_retries": len(retry),
                   "rails_linux": len(rail_rows), "rails_windows": len(rail_rows),
                   "original_instruction_cases": len(pages) + len(truncated) + len(retry) + 2 * len(rail_rows)},
        "rejected_select": pages, "mixed_f2": truncated, "repeated_ec_retries": retry, "rail_edits": rail_rows,
        "legacy_quirk": {
            "w790_ocp_rejected_select_uses_prior_page": "The four OCP helpers continue on the previously "
                    "selected page when their simulated byte-write page select is discarded.",
            "applied_after_discard": "The second Apply shows its notice after a discarded OCP page selection.",
            "mixed_ehv_loadline_page": "EHV 0x28 first selects page 1 then writes page 0. The EHV 0x46 "
                    "writer requests page 1 once. Both live in the same second Apply slot.",
            "word_ready_on_poll_51_reissues": "Two consecutive late completions submit the word request three times.",
            "word_timeout_uses_return_registers": "The word path still consumes EC registers 4 and 5 on timeout.",
            "w790_rail_ec_byte_timeout": "The byte reader still consumes register 4 when both late retries time out.",
            "w790_rail_offset_byte_wrap": "Linux rail offsets wrap at the low byte; the Windows slot caps at 1800.",
            "w790_rail_applied_after_refusal": "An empty rail edit issues no write, and the Apply notice still appears."
        },
        "r5": "Model all four 0xbc load-line/OCP edits in one second Apply, with F2 vector failure stopping "
              "later writes and the notice; test the physical page after a discarded load-line selection."
    }
    encoded = json.dumps(report, indent=2) + "\n"
    if args.check:
        require(json.loads(encoded) == json.loads(args.check.read_bytes()), "W790 adversarial replay mismatch")
    if args.output:
        args.output.write_bytes(encoded.encode("utf-8"))
    elif not args.check and not args.probe:
        print(encoded, end="")
    if args.probe_output and not args.probe:
        parser.error("--probe-output requires --probe")
    if args.probe:
        simulation = compare_core(args.probe, report)
        summary = json.dumps(simulation, indent=2) + "\n"
        if args.probe_output:
            args.probe_output.write_bytes(summary.encode("utf-8"))
        else:
            print(summary, end="")


if __name__ == "__main__":
    main()

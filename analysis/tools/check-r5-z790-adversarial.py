#!/usr/bin/env python3
"""Cross-check the two Z790 R5 public decoders with independently combined original ELF runs."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import subprocess

from capstone import Cs, CS_ARCH_X86, CS_MODE_64


TOOLS = Path(__file__).resolve().parent
TIMING = runpy.run_path(str(TOOLS / "replay-r5-z790-a.py"))
TVB = runpy.run_path(str(TOOLS / "replay-r5-z790-b.py"))
BUSY = 1 << 63
U32 = (1 << 32) - 1


def word(value):
    return f"0x{value:016x}"


def checked(actual, expected, case):
    if actual != expected:
        raise ValueError(f"{case}: {actual!r} differs from {expected!r}")


def instruction_anchors(image):
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    points = (("MMIO timing group read", 0x8ad94a), ("MMIO stream insertion", 0x8ada4f),
              ("QTextEdit setText", 0x8afce4), ("ADL3 mailbox call", 0x305f30),
              ("initial mailbox read", 0x23b067), ("first ready exit", 0x23b072),
              ("100 further reads", 0x23b074), ("exhausted poll budget exit", 0x23b082),
              ("subsequent mailbox read", 0x23b092), ("busy poll back edge", 0x23b09d),
              ("ADL3 stream insertion", 0x305fc4),
              ("Intel Controls Write", 0x851f80), ("TVB bit 3 setter", 0x37fe50),
              ("TVB bit 3 operand read", 0x37fec2), ("TVB bit 3 SET", 0x37feea),
              ("TVB bit 4 setter", 0x37ff10), ("TVB bit 4 operand read", 0x37ff82),
              ("TVB bit 4 SET", 0x37ffaa), ("independent report call", 0x328363))
    result = []
    for name, address in points:
        instruction = next(decoder.disasm(image.read(address, 15), address, count=1))
        result.append({"name": name, "rva": hex(address), "bytes": instruction.bytes.hex(),
                       "instruction": (instruction.mnemonic + " " + instruction.op_str).rstrip()})
    return result


def decode(probe, which, data):
    raw = subprocess.check_output([str(probe), which], input=json.dumps(data).encode())
    lines = raw.decode("utf-8").replace("\r\n", "\n").split("\n")
    if which == "z790":
        error = int(lines[0])
        return error, {} if error else json.loads(lines[1])
    error, panel = lines[0].split("\t")
    fields = {}
    for line in lines[2:]:
        if line:
            control, label, encoded, display, visible = line.split("\t")
            fields[control] = (label, encoded, display, visible == "1")
    return int(error), {"panel": panel, "fields": fields}


def rtl(slot):
    return [word(0xff19ff1919ff19ff ^ ((0xff << 56) if i == slot else 0)) for i in range(4)]


def timing_cases(image, probe):
    predicate = TIMING["KMOD"]["Display"](image)
    observations = []
    native_count = 0
    for bank in (0, 1):
        for channel, target in enumerate((1, 3, 2, 4)):
            for scenario in ("complete", "missing-two-words", "pending-fourth", "pending-sixth"):
                case = f"controller-{bank}/mailbox-{target}/{scenario}"
                seed = (0xab124000 ^ (target << 22)) + bank * 0xa712
                words = [(seed ^ ((i + 1) * 0x14c39a77)) & U32 for i in range(5)]
                adjacent = words[1] & 0xffffff | ((0x9e + bank + target) << 24)
                # The channels need not be the same in the two separate windows.
                # For every controller, vary all four independent ADL Times target IDs.
                replies = {
                    "complete": [BUSY | 0x51003311, (0x21 << 32) | 0x93004422],
                    "missing-two-words": [BUSY | 0x39000011] * 100 + [BUSY | 0x59002200],
                    "pending-fourth": [BUSY | 0x17002211] * 99 + [BUSY | 0x71004433],
                    "pending-sixth": [0x82000000 | target],
                }[scenario]
                observations_in, inputs = [], []
                for i, (name, offset, _, _) in enumerate(TIMING["FIELDS"]):
                    states = [0x100000001, 0, 1]
                    value = words[i]
                    if scenario == "missing-two-words" and i >= 3:
                        value = None
                    if scenario == "pending-fourth" and i == 3:
                        states, value = [0, 0x100000001, 2], None
                    status = "error" if i == 2 else "ok"
                    kmod = {"completion_reads": [word(x) for x in states], "request_status": status}
                    if value is not None:
                        kmod["returned_word"] = word(value)
                    inputs.append({"field": name, "offset": f"0x{bank * 65536 + offset:08x}",
                                   "kmod_result": kmod})
                    observations_in.append((states, value, status))
                    if states[-1] != 1:
                        break
                cut = scenario == "pending-sixth"
                result = TIMING["main_page"](image, predicate, bank, "kmod", observations_in,
                                             later_wait=cut, missing_witness=0, adjacent_word=adjacent)
                native_count += 1
                if scenario == "missing-two-words":
                    opposite = TIMING["main_page"](image, predicate, bank, "kmod", observations_in,
                                                  missing_witness=U32, adjacent_word=adjacent)
                    native_count += 1
                    checked([r["witness_value"] for r in opposite["fields"][3:]], [127, 127], case)
                    checked([r["witness_value"] for r in result["fields"][3:]], [0, 0], case)
                    checked(opposite["widget_sha256"] != result["widget_sha256"], True, case)
                mb = TIMING["adl_times"](image, target, replies)
                native_count += 1
                published = result["set_text_executed"]
                cap = {"format": "octool-intel-adl-reset-rows-v1", "cpu": "intel-06_b7",
                       "host_bridge": "8086:a700", "rtl": rtl(2 if bank else 0), "mmio_reads": inputs,
                       "set_text_observed": published, "capture_timeout": scenario.startswith("pending"),
                       "trefsbrd_sources": {"mmio": {"offset": f"0x{bank * 65536 + 0xe008:08x}",
                                                    "raw": f"0x{adjacent:08x}"},
                                            "mailbox": {"rtl": rtl(channel), "selected_row": 0,
                                                        "request": word((0x8000081e | target << 16) << 32),
                                                        "reads": [word(x) for x in replies]}}}
                if cut:
                    cap["following_read"] = {"offset": f"0x{bank * 65536 + 0xe074:08x}",
                                             "kmod_result": {"completion_reads": [word(0x100000001)]}}
                error, decoded = decode(probe, "z790", cap)
                checked(error, 0, case)
                checked((decoded["controller"], decoded["set_text_observed"]), (bank, published), case)
                rows = decoded["fields"]
                for i, field in enumerate(result["fields"]):
                    checked((rows[i]["name"], rows[i]["buffered"], rows[i]["display"], rows[i]["confirmed"]),
                            (field["field"], field["value"], field["value"] if published else None,
                             field["confirmed"]), case)
                if scenario == "pending-fourth":
                    checked((rows[4]["status"], rows[4]["buffered"]), ("not_reached_in_trace", None), case)
                mmio, mailbox = rows[5:]
                checked((mmio["buffered"], mmio["display"]),
                        (result["previous_trefsbrd"], result["previous_trefsbrd"] if published else None), case)
                # A sampled busy word is visible in last_reply. The third ADL Times row is
                # only appended after the native accessor actually leaves its poll loop.
                checked((mailbox["target_id"], mailbox["buffered"], mailbox["display"], mailbox["confirmed"],
                         mailbox["last_reply"]), (target, mb["formatted"], mb["formatted"], mb["confirmed"],
                                                  word(int(mb["last_reply"], 16))), case)
                expected_comparison = "unpublished" if not published or mb["formatted"] is None else "unconfirmed"
                checked(decoded["trefsbrd_comparison"], expected_comparison, case)
                observations.append({"case": case, "mmio_buffered": [r["buffered"] for r in rows[:5]],
                                     "published": published, "mmio_trefsbrd": mmio["display"],
                                     "mailbox_reads": mb["reads"], "mailbox_last_reply": mailbox["last_reply"],
                                     "mailbox_trefsbrd": mailbox["display"], "comparison": decoded["trefsbrd_comparison"]})
    return native_count, observations


def board(action, **kwargs):
    return {"schema": 1, "board": "z790", "pci_vendor": 0x8086, "action": action,
            "inputs": {"pci_device": 0xa700, "hedt_bdf": -1, **kwargs}}


def tvb_cases(image, qt, probe):
    observations, reports = [], []
    # Both poll/operand pairs can contain preserved output pointers, independent
    # high words, and statuses inconsistent with a previous bus request.
    reads = [BUSY | 0x991, None, 0x5600000f12, BUSY | (0xfe << 32) | 0x3a905daa,
             None, BUSY | 0x3e11f7d2, 0x1100000008, None]
    for index in (17, 18):
        seq = reads if index == 17 else reads[:4]
        for cut in range(len(seq) + 1):
            for text, ok, accepts in (("\u2007+02\u202f", True, [False, False]),
                                      ("1\x00x", False, [True, False]),
                                      ("000000000000000000004294967295", False, [False, True])):
                case = f"{index}/prefix-{cut}/" + repr(text)
                sample = seq[:cut]
                old = TVB["replay"](image, qt, index, text, sample, accepts, ok)
                sets = [w for w in old["writes"] if w["command"] == "SET"]
                cap = board("tvb-write", combo_index=index, edit=text, wrapper_ok=ok,
                            reads=[word(v) if v is not None else None for v in sample],
                            set_accepts=accepts[:len(sets)])
                error, new = decode(probe, "board", cap)
                checked((error, new["panel"]), (0, "intel_ctl"), case)
                fields = new["fields"]
                checked(int(fields["converted_uint"][1]), old["converted_uint"], case)
                checked([v[1] for k, v in fields.items() if k.endswith(("_get", "_set"))],
                        [w["word"] for w in old["writes"]], case)
                checked([v[2] == "accepted" for k, v in fields.items() if k.endswith("_set")],
                        [w["simulated_set_accepted"] for w in sets], case)
                checked([v[1] for k, v in fields.items() if "_poll_" in k or k.endswith("_operand")],
                        [r["outputs"] for r in old["reads"]], case)
                expected_wait = old["awaiting"]
                if expected_wait:
                    checked(fields["awaiting"][1], f"bit{expected_wait['bit']}.{expected_wait['read']}", case)
                    checked("notice" in fields, False, case)
                else:
                    checked(list(fields["notice"][1:3]), old["dialog"][1:], case)
                checked(any(k.startswith("report_") for k in fields), False, case)
                observations.append({"option": index, "prefix": cut, "edit": text, "wrapper_ok": ok,
                                     "set_words": [[w["word"], w["simulated_set_accepted"]] for w in sets],
                                     "waiting": fields["awaiting"][1] if expected_wait else None,
                                     "notice": old["dialog"]})
    for mask in (0, 8, 16, 24):
        for rkl in (False, True):
            raw = BUSY | (0x43 << 32) | mask
            case = f"report/{mask}/{rkl}"
            original = TVB["report_read"](image, raw, False, False, rkl)
            error, result = decode(probe, "board", board("tvb-report", wrapper_ok=False, rocket_lake=rkl,
                                                          reads=[word(raw)]))
            fields = result["fields"]
            checked((error, result["panel"], fields["report_word"][2]), (0, "intel_report", "unconfirmed"), case)
            checked([[v[0], v[1] == "1"] for k, v in fields.items() if k.startswith("report_bit")],
                    original["rows"], case)
            checked("notice" in fields, False, case)
            reports.append({"word": word(raw), "rocket_lake": rkl, "rows": original["rows"]})
    return observations, reports


def reject_cases(probe):
    short = board("tvb-write", combo_index=17, edit="1", reads=[word(BUSY)], set_accepts=[])
    quit_before_set = {"set_accepts": [False]}
    mutations = {"unobserved rejection": quit_before_set, "foreign bundle device": {"pci_device": 0x14a4},
                 "HEDT panel": {"hedt_bdf": 0}, "oversized mailbox word": {"reads": ["0x10000000000000000"]}}
    for name, change in mutations.items():
        cap = {**short, "inputs": {**short["inputs"], **change}}
        error, _ = decode(probe, "board", cap)
        checked(error != 0, True, name)
    rejected = list(mutations)
    capture = json.loads((TOOLS.parent / "fixtures/z790-adl-reset-rows-simulated.json").read_bytes())
    for name in ("wrong bank in following read", "pending prior timing group", "fifth field after fourth waits",
                 "wrong independently selected target", "claimed publication before fifth call"):
        cap = json.loads(json.dumps(capture))
        if name == "wrong bank in following read":
            cap["following_read"] = {"offset": "0x0001e074", "raw": "0x00000000"}
        elif name == "pending prior timing group":
            cap["set_text_observed"] = False
            cap["trefsbrd_sources"]["mmio"] = {"offset": "0x0000e008", "mapping_unobserved": True}
        elif name == "fifth field after fourth waits":
            cap["set_text_observed"] = False
            cap["mmio_reads"][3].pop("raw")
            cap["mmio_reads"][3]["kmod_result"] = {"completion_reads": [word(0x100000001)]}
        elif name == "wrong independently selected target":
            cap["trefsbrd_sources"]["mailbox"]["rtl"] = rtl(3)
        else:
            cap["mmio_reads"].pop()
        error, _ = decode(probe, "z790", cap)
        checked(error != 0, True, name)
        rejected.append(name)
    return rejected


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--elf", type=Path, required=True)
    ap.add_argument("--probe", type=Path, required=True, help="r3-boundary-probe linked to the current shared core")
    ap.add_argument("--check", type=Path)
    ap.add_argument("--output", type=Path)
    args = ap.parse_args()
    elf, probe = args.elf.resolve(), args.probe.resolve()
    image = TIMING["Image"](elf)
    if hashlib.sha256(image.data).hexdigest() != TVB["legacy"]["ELF_SHA"]:
        raise ValueError("unexpected Linux ELF")
    native_a, a = timing_cases(image, probe)
    write, report = tvb_cases(TVB["legacy"]["Image"](elf), TVB["qt_number"]["OriginalQt"](elf), probe)
    rejected = reject_cases(probe)
    evidence = {"schema": 1, "platform": "Z790", "elf_sha256": hashlib.sha256(image.data).hexdigest(),
                "input": "OCPak_1506/octool-linux/octool", "hardware_accessed": False,
                "entry_points": ["parseIntelMemoryCapture/intelMemoryJson", "decodeBoardPanelCapture"],
                "instruction_anchors": instruction_anchors(image),
                "original_code": {"MMIO timing group read": "0x8ad94a", "QTextEdit setText": "0x8afce4",
                                  "ADL3 mailbox call": "0x305f30", "ADL3 stream number": "0x305fc4",
                                  "Intel Controls write": "0x851f80", "TVB setters": ["0x37fe50", "0x37ff10"],
                                  "report call": "0x328363"},
                "counts": {"native_mmio_pages_and_adl3_groups": native_a, "public_timing_captures": len(a),
                           "native_and_public_tvb_writes": len(write), "native_and_public_reports": len(report),
                           "additional_public_rejections": len(rejected),
                           "native_executions": native_a + len(write) + len(report),
                           "public_captures": len(a) + len(write) + len(report) + len(rejected)},
                "legacy_quirk": ["unbounded_completion_poll", "z790_adl_mailbox_unconfirmed_value_printed",
                                 "z790_tvb_voltage_opt_also_writes_vmax", "z790_tvb_second_read_overrides_ready_word",
                                 "z790_tvb_rejected_set_still_reports_applied", "z790_tvb_invalid_text_clears_disable_bits",
                                 "z790_tvb_report_formats_unconfirmed_word", "z790_tvb_report_vmax_sress_label"],
                "timing": a, "tvb_writes": write, "independent_reports": report, "rejected": rejected,
                "correction": "Before 101 busy ADL Times reads the last mailbox word is observable, but its value has not reached the original stream insertion. Keep last_reply and leave buffered/display unknown.",
                "r6": "Follow the sixth E074 timing descriptor and its neighbours to publication, and compare the adjacent per-core ratio slot's second editor and independent report."}
    raw = (json.dumps(evidence, indent=2) + "\n").encode()
    if args.check and args.check.read_bytes() != raw:
        raise ValueError("the archived adversarial observations differ")
    if args.output:
        args.output.write_bytes(raw)
    print(json.dumps(evidence["counts"]))


if __name__ == "__main__":
    main()

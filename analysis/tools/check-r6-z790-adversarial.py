#!/usr/bin/env python3
"""Cross R6 Z790 timing and OCMB boundaries on the original ELF and the public decoders."""

import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
MASK = (1 << 64) - 1
BUSY = 1 << 63
TARGETS = (1, 3, 2, 4)
SEEDS = (0x9134567890abcdf5, 0x6ecba9876f54320a)
SAMPLE = 0x457c6385a511d66e
TIMINGS = (("reset_on_command", 0xe0bc), ("reset_delay", 0xe0bc), ("tCAL", 0xe088),
           ("tXPDLL", 0xe050), ("tXP", 0xe050), ("tAONPD", 0xe074), ("tZQCS", 0xe448),
           ("oref_ri", 0xe438), ("refresh_hp_wm", 0xe438), ("refresh_panic_wm", 0xe438),
           ("tREFIx9", 0xe438))


def word(n):
    return f"0x{n:016x}"


def sha(value):
    return hashlib.sha256(value).hexdigest()


def same(actual, expected, context):
    if actual != expected:
        raise ValueError(f"{context}: {actual!r} != {expected!r}")


def rtl(slot):
    return [word(0 if i == slot else MASK) for i in range(4)]


def timing_input(bank, target, kind):
    stamp = (target << 8) + (bank << 5)
    codes = [0x19, 0x6ce, 0xab, 0x5, 0xc, 0x8e]
    # The four consecutive E438 transfers observe four incompatible words on one offset.
    shifts = [0, 10, 0, 8, 12, 24]
    masks = [0x3f, 0x7ff, 0xff, 0xf, 0xf, 0xff]
    source = [((0xa5917628 * (i + 1) + stamp) & 0xffffffff & ~(mask << shift))
              | (((codes[i] + target + bank) & mask) << shift)
              for i, (shift, mask) in enumerate(zip(shifts, masks))]
    rows = [([0x100000001, 1], raw, "error" if i == 1 else "ok") for i, raw in enumerate(source)]
    trefi = ([0x100000001, 1], 0xa5b80000 | (0x23147 + stamp), "ok")
    replies = [BUSY | ((stamp + i * 11) & 0x3ffff) for i in range(100)]
    following = kind == "later-wait"
    if kind == "third-word-wait":
        rows = rows[:5]
        rows[4] = ([1 << 32, 0x100000001], None, "error")
        replies.append(0x23876)
    elif kind == "missing-two-words":
        for i in (2, 5):
            rows[i] = ([1], None, "ok")
        replies.append(0x4700000000 | 0x30c21)
    elif kind == "last-busy":
        replies.append(BUSY | (0x2d410 + stamp))
    elif kind == "earlier-trefi-wait":
        trefi = ([0x100000001, 2], None, "ok")
        rows = []
        replies.append(0x17422 + stamp)
    elif kind != "later-wait":
        raise ValueError(kind)

    def kmod(observation):
        samples, payload, state = observation
        result = dict(completion_reads=[word(s) for s in samples], request_status=state)
        if payload is not None:
            result["returned_word"] = word(payload)
        return {"kmod_result": result}

    base = bank << 16
    mmio = [dict(field=field, offset=f"0x{base + addr:08x}", **kmod(observation))
            for (field, addr), observation in zip(TIMINGS, ([([1], 0, "ok")] * 5 + rows) if rows else [])]
    published = kind in ("last-busy", "missing-two-words")
    doc = dict(format="octool-intel-adl-refresh-rows-v1", cpu="intel-06_b7", host_bridge="8086:a700",
               rtl=rtl(2 if bank else 0), mmio_reads=mmio, simulated_d800_type=(target + bank) & 1,
               set_text_observed=published, trefi_sources={
                   "mmio": dict(offset=f"0x{base + 0xe43c:08x}", **kmod(trefi)),
                   "mailbox": dict(rtl=rtl(TARGETS.index(target)), selected_row=0,
                                   request=word((0x8000011e | target << 16) << 32),
                                   reads=[word(v) for v in replies])})
    if following:
        doc["following_read"] = dict(offset=f"0x{base + 0xe440:08x}", **kmod(([0x100000001], None, "ok")))
    return doc, rows, trefi, replies, following


def layout(names, labels):
    same(names[36], labels[33], "first stored round-trip name")
    return [len(names), len(labels), names[33:36], 36, 33]


def timing_expected(a, page, image, bank, target, kind, doc, rows, trefi, replies, following):
    def run(witness):
        return page.run(bank, "kmod", rows, following_wait=following, trefi=trefi,
                        witness=witness, dram_type=doc["simulated_d800_type"])
    page_out = run(0)
    same(page_out["dram_type_register_reads"], 0, "the E448 label did not query DRAM type")
    native_count = 2
    if kind == "missing-two-words":
        alternate = run(0xffffffff)
        same([alternate["fields"][i]["witness_value"] for i in (2, 5)], [255, 255], kind)
        same([page_out["fields"][i]["witness_value"] for i in (2, 5)], [0, 0], kind)
        same(page_out["widget_sha256"] != alternate["widget_sha256"], True, kind)
        native_count += 1
    groups, finished, labels = a["mailbox"](image, target, replies)
    event = groups[8]
    same(event["index"], 1, kind)
    published = page_out["set_text_executed"]
    same(published, doc["set_text_observed"], kind)
    projected = [[f["field"], f["value"], f["value"] if published else None, f["confirmed"]]
                 for f in page_out["fields"]]
    for name, _ in TIMINGS[5 + len(projected):]:
        projected.append([name, None, None, False])
    early = page_out["trefi"]
    evidence = dict(rows=projected, mmio=[early["formatted"], early["display"], early["confirmed"]],
                    mailbox=[target, word(int(event["last_reply"], 16)), event["formatted"],
                             event["formatted"], event["confirmed"]], published=published)
    if finished:
        names = [g["field"] for g in groups]
        same(labels, names[:33] + names[36:], kind)
        evidence["layout"] = layout(names, labels)
    return evidence, native_count


def timing_public(out, include_layout):
    fields = out["fields"]
    match = dict(rows=[[r["name"], r["buffered"], r["display"], r["confirmed"]] for r in fields[5:11]],
                 mmio=[fields[11][k] for k in ("buffered", "display", "confirmed")],
                 mailbox=[fields[12][k] for k in ("target_id", "last_reply", "buffered", "display", "confirmed")],
                 published=out["set_text_observed"])
    if include_layout:
        known = out["adl_times_layout"]
        same([known["first_omitted_ordinal"], known["first_stored_rtl_ordinal"],
              known["first_rtl_descriptor_ordinal"]], [33, 33, 36], "parallel descriptor/name vectors")
        match["layout"] = [known["descriptor_count"], known["stored_label_count"], known["omitted_stored_labels"],
                           known["first_rtl_descriptor_ordinal"], known["first_stored_rtl_ordinal"]]
    return match


def board(action, data):
    return dict(schema=1, board="z790", pci_vendor=0x8086, action=action,
                inputs=dict(pci_device=0xa700, hedt_bdf=-1, **data))


def ratio_specs():
    for option in (5, 6):
        for cut in range(9):
            if option == 5:
                reads = [BUSY, 0x22443311, 0xccf0744d, 0x87, 0x00a5, 0xe010a7f0, BUSY, 0x77]
                core = "\u2007+1\u202f"
                groups, targets = [1, 8], [2, 0xfffffffe]
            else:
                reads = [BUSY, 0xfeedbd09, 0x99772022, BUSY | 0x0a48, 0x11226688, 0x78eabb99]
                if cut > len(reads):
                    continue
                core = "4294967295"
                groups, targets = [65535, 0], [0xfffffffe] * 2
            truncated = [word(n) for n in reads[:cut]]
            yield (f"index{option}-prefix-{cut}", dict(option=option, value_text="\u2007+0258\u202f", core_text=core,
                   core_count=2, groups=groups, targets=targets, reads=truncated, set_accepts=[False, True],
                   wrapper_ok=False))
    for core in ("1", "4294967295", "not-a-number"):
        # Full override falls before both group and target bounds. The invalid nonempty text resolves to zero.
        for targets in ([], [33]):
            reads = [1, 0xe75144ac, 0x501]
            if core == "not-a-number" and targets:
                reads += [0, 0x7c324af9, 0x51]
            yield (f"override-before-bound-{core}-{len(targets)}",
                   dict(option=5, value_text="513", core_text=core, core_count=1, groups=[2], targets=targets,
                        reads=[word(n) for n in reads], set_accepts=[False, False], wrapper_ok=True))


def native_wrapper(b, image, view, seed, transferred):
    # Relative to the two *actual* wrapper stack frames. Only libc is simulated;
    # the caller's output pointers and both 32-bit copies execute as original code.
    targeted = view == "panel"
    m = b["machine"](image)
    lo, hi = m.alloc(8), m.alloc(8)
    m.qword(lo, MASK)
    m.qword(hi, MASK)
    m.qword(m.reg("rsp") - 0x80, seed)
    for reg, val in (("edi", 0x150), ("rsi", lo), ("rdx", hi), ("ecx", 0xfffffffe)):
        m.set(reg, val)
    trace = []
    path = "/dev/cpu/-2/msr" if targeted else "/dev/cpu/0/msr"
    descriptor = 0xffffffff if transferred < 0 else 5

    def format_path():
        same(b["ascii_at"](image, m.reg("rcx")), "/dev/cpu/%d/msr", "format")
        same(m.reg("r8d"), 0xfffffffe if targeted else 0, "signed CPU path")
        m.uc.mem_write(m.reg("rdi"), path.encode("ascii") + bytes(1))
        trace.append("format")
        return len(path)

    def open_file():
        same(bytes(m.uc.mem_read(m.reg("rdi"), len(path) + 1)), path.encode("ascii") + bytes(1), "open")
        same(m.reg("esi"), 0, "open mode")
        trace.append("open")
        return descriptor

    def seek():
        same([m.reg(k) for k in ("edi", "esi", "edx")], [descriptor, 0x150, 0], "seek")
        trace.append("seek")
        return MASK if transferred < 0 else 0x150

    def read():
        same([m.reg("edi"), m.reg("edx"), m.integer(m.reg("rsi"), 8)], [descriptor, 8, seed], "read")
        if transferred > 0:
            m.uc.mem_write(m.reg("rsi"), struct.pack("<Q", SAMPLE)[:transferred])
        trace.append("read")
        return transferred & 0xffffffff

    def close():
        same(m.reg("edi"), descriptor, "close")
        trace.append("close")
        return 0xffffffff if transferred < 0 else 0

    for addr, hook in ((0x14e720, format_path), (0x14cfc0, open_file), (0x14a880, seek),
                       (0x14d910, read), (0x14ca00, close)):
        m.hook(addr, hook)
    m.run(0x36f880 if targeted else 0x36f7d0, b["STOP"])
    same(trace, ["format", "open", "seek", "read", "close"], "original libc calls")
    return m.integer(lo, 4) | m.integer(hi, 4) << 32


def read_input(view, payload):
    return dict(view=view, ordinal=0, groups=[0xffff], targets=[0xfffffffe],
                reads=([word(0x23334455)] if view == "global-refresh" else []) + [payload],
                wrapper_ok=False, set_accepts=[])


def decision(out):
    end = out["boundary"]
    return [end["kind"], end.get("phase") or end.get("vector")] if end else None


def source_trace(out):
    transactions = []
    for e in out["events"]:
        if e["op"] == "read":
            transactions.append(["read", e["target"], e["outputs"], e["phase"]])
        else:
            transactions.append(["set" if "mock_accepted" in e else "get", e["target"], e["word"],
                                 e.get("mock_accepted")])
    return dict(trace=transactions, lookups=out["lookups"], boundary=decision(out),
                notice=(out["dialog"][1:] if out["dialog"] else None))


def product_trace(rows):
    events, lookups = [], []
    fields = {f["control"]: f for f in rows}
    for f in rows:
        key = f["control"]
        if re.fullmatch(r"(read|get|set)_\d+", key):
            op = key.split("_", 1)[0]
            target = None if f["label"] == "global" else int(f["label"].split(" ")[1])
            state = f["display"] if op == "read" else (f["display"] == "accepted" if op == "set" else None)
            events.append([op, target, f["raw"], state])
        elif re.fullmatch(r"(target|group)_index_\d+", key):
            lookups.append([key.split("_")[0], int(f["raw"])])
    def pair(k):
        return [fields[k]["raw"], fields[k]["display"]] if k in fields else None
    return dict(trace=events, lookups=lookups, boundary=pair("boundary"), notice=pair("notice"))


def mask_text(value, known):
    return "0x" + "".join(format((value >> bit) & 15, "x") if (known >> bit) & 15 == 15 else "?"
                          for bit in range(60, -1, -4))


def invalid_captures():
    for reason in ("wrong-duplicate-offset", "wrong-duplicate-name", "premature-setText",
                   "102-mailbox-replies", "wrong-command-index", "wrong-target"):
        doc = timing_input(1, 3, "later-wait")[0]
        mb = doc["trefi_sources"]["mailbox"]
        if reason == "wrong-duplicate-offset":
            doc["mmio_reads"][9]["offset"] = "0x0000e438"
        elif reason == "wrong-duplicate-name":
            doc["mmio_reads"][8]["field"] = "refresh_panic_wm"
        elif reason == "premature-setText":
            doc["set_text_observed"] = True
        elif reason == "102-mailbox-replies":
            mb["reads"] += [word(BUSY), word(1)]
        elif reason == "wrong-command-index":
            mb["request"] = word((0x8000081e | 3 << 16) << 32)
        else:
            mb["rtl"] = rtl(2)
        yield reason, "timing-reject", doc, {"rejected": True}, 0
    for reason in ("nine-byte-read", "malformed-stack", "foreign-pci-host"):
        transfer = dict(transfer_result=9 if reason == "nine-byte-read" else 4, transfer_word=word(SAMPLE))
        if reason == "malformed-stack":
            transfer["stack_seed"] = "0x10000000000000000"
        doc = board("ocmb-ratio-read", read_input("panel", transfer))
        if reason == "foreign-pci-host":
            doc["inputs"]["pci_device"] = 0xa700 - 1
        yield reason, "board-reject", doc, {"rejected": True}, 0


def partial_override(native):
    for n in (-1, 0, 1, 2, 3, 4, 7, 8):
        words = [word(0x1433), None, word(0x08), word(0x23), word(0x4532abef), word(0x05)]
        inputs = dict(option=5, value_text="539", core_text="invalid", core_count=1, groups=[1],
                      targets=[0xfffffffe], reads=words, set_accepts=[False, True], wrapper_ok=False)
        expected = None
        if native:
            _, b, _, image, qt = native
            runs, operands = [], []
            for seed in SEEDS:
                value = native_wrapper(b, image, "global-refresh", seed, n)
                operands.append(value)
                words[1] = word(value)
                actual = b["run_write"](image, qt, inputs)
                same([actual["boundary"], actual["dialog"]], [None, None], "selected slot completes")
                runs.append([int(e["word"], 16) for e in actual["events"] if "mock_accepted" in e])
            same(len(runs[0]), 2, "override and selected SET")
            same(runs[0][1], runs[1][1], "selected ratio independent of override suffix")
            known = MASK ^ (operands[0] ^ operands[1])
            set_known = MASK ^ (runs[0][0] ^ runs[1][0])
            same(set_known & 8, 8, "index 5 forces bit three in the override")
            expected = dict(operand=[mask_text(operands[0], known), word(known)],
                            override=[mask_text(runs[0][0], set_known), word(set_known), "rejected"],
                            selected=[word(runs[0][1]), "accepted"], core=0, boundary=None, notice=None)
        words[1] = dict(transfer_result=n, transfer_word=word(SAMPLE))
        yield f"operand-suffix-survives-override-{n}", "partial-set", board("ocmb-ratio-write", inputs), expected, 4


def review_cases(native=None):
    if native:
        a, b, image, ratio_image, qt = native
        page = a["PageHarness"](image)
    for bank in (0, 1):
        for target in TARGETS:
            for kind in ("later-wait", "third-word-wait", "missing-two-words", "last-busy", "earlier-trefi-wait"):
                doc, rows, early, replies, wait = timing_input(bank, target, kind)
                name = f"MC{bank}-target{target}-{kind}"
                exp, count = (timing_expected(a, page, image, bank, target, kind, doc, rows, early, replies, wait)
                              if native else (None, 3 if kind == "missing-two-words" else 2))
                yield name, "timing", doc, exp, count
    for name, inputs in ratio_specs():
        exp = source_trace(b["run_write"](ratio_image, qt, inputs)) if native else None
        yield name, "write", board("ocmb-ratio-write", inputs), exp, 1
    for view in ("panel", "global-refresh"):
        for n in (-1, 0, 1, 2, 3, 4, 5, 6, 7, 8):
            arrivals = [native_wrapper(b, ratio_image, view, seed, n) for seed in SEEDS] if native else []
            mask = (1 << (8 * max(0, n))) - 1
            if native:
                same(arrivals[0] ^ arrivals[1], MASK ^ mask, "complementary native stack witnesses")
            for i, seed in enumerate((*SEEDS, None)):
                transfer = dict(transfer_result=n, transfer_word=word(SAMPLE))
                if seed is not None:
                    transfer["stack_seed"] = word(seed)
                doc = board("ocmb-ratio-read", read_input(view, transfer))
                # Count the two short-read wrappers once per view/length. Also count
                # each full original readback on the known returned word exactly once.
                count = (3 if i == 0 else 1) if i < 2 else 0
                exp = None
                if native and i < 2:
                    value = arrivals[i]
                    result = b["run_readback"](ratio_image, read_input(view, word(value)))
                    last = result["global_sample"] if view == "global-refresh" else (
                        int(result["published"][0]) if result["published"] else None)
                    exp = dict(raw=word(value), known=word(MASK), boundary=decision(result), published=last)
                elif native:
                    # At this observation both seeded executions are compatible. For an
                    # unobserved top byte, a ready branch and a busy branch are both possible.
                    value = arrivals[0]
                    why = None
                    if view == "panel" and mask != MASK:
                        why = ["unconfirmed_busy", "read_per_core_ready"]
                    elif not (mask & 255):
                        why = ["unconfirmed_payload", "ratio low byte"]
                    exp = dict(raw=mask_text(value, mask), known=word(mask), boundary=why,
                               published=None if why else value & 255)
                yield f"{view}-read{n}-seed{i}", "short-read", doc, exp, count
    yield from partial_override(native)
    yield from invalid_captures()


def compare(kind, document, output, expected):
    if kind == "timing":
        return timing_public(output, "layout" in expected)
    if kind == "write":
        return product_trace(output)
    if kind.endswith("-reject"):
        return output
    fields = {f["control"]: f for f in output}
    if kind == "partial-set":
        def with_mask(key):
            return [fields[key]["raw"], fields.get(key + "_mask", {"raw": word(MASK)})["raw"]]
        return dict(operand=with_mask("read_1"), override=with_mask("set_0") + [fields["set_0"]["display"]],
                    selected=[fields["set_1"][k] for k in ("raw", "display")],
                    core=int(fields["selected_core"]["raw"]), boundary=fields.get("boundary"), notice=fields.get("notice"))
    key = "read_1" if document["inputs"]["view"] == "global-refresh" else "read_0"
    last = fields.get("ratio") or fields.get("global_sample")
    stop = fields.get("boundary")
    return dict(raw=fields[key]["raw"], known=fields.get(key + "_mask", {"raw": word(MASK)})["raw"],
                boundary=[stop["raw"], stop["display"]] if stop else None,
                published=int(last["raw"]) if last else None)


def execute(binary, document, kind, scratch, cli):
    timing = kind.startswith("timing")
    rejected = kind.endswith("-reject")
    if cli:
        path = scratch / "input.json"
        path.write_bytes(json.dumps(document).encode())
        action = "intel-memory-decode" if timing else "board-panel-decode"
        process = subprocess.run([str(binary), action, "--file", str(path)], capture_output=True, timeout=20)
        reply = json.loads(process.stdout)
        same((process.returncode == 0, reply["ok"]), (not rejected, not rejected), action)
        if rejected:
            return {"rejected": reply["error"] != 0}
        same(reply["ok"], True, action)
        return reply["data"]["memory" if timing else "fields"]
    action = "z790" if timing else "board"
    lines = subprocess.check_output([str(binary), action], input=json.dumps(document).encode()).decode().splitlines()
    if rejected:
        return {"rejected": int(lines[0].split("\t")[0]) != 0}
    same(lines[0].split("\t")[0], "0", action)
    if timing:
        return json.loads(lines[1])
    result = []
    for line in lines[2:]:
        control, label, raw, display, visible = line.split("\t")
        result.append(dict(control=control, label=label, raw=raw, display=display, visible=visible == "1"))
    return result


def sources(elf):
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64
    a = runpy.run_path(str(HERE / "replay-r6-z790-a.py"))
    b = runpy.run_path(str(HERE / "replay-r6-z790-b.py"))
    image = a["Image"](elf)
    digest = sha(image.data)
    same(digest, b["LEGACY"]["ELF_SHA"], "OCTool 1.5.06 ELF")
    points = [0x8ad348, 0x8ad359, 0x8ad364, 0x8ad94a, 0x8ada4f, 0x8afce4, 0x8abc0b, 0x3050ab,
              0x23b072, 0x23b082, 0x8478b6, 0x8523a7, 0x37b8fe, 0x37b93e, 0x36f7d0, 0x36f880,
              0x36f8ec, 0x37422b, 0x375ba3]
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    windows = []
    for address in points:
        ins = next(decoder.disasm(image.read(address, 15), address, count=1))
        windows.append(dict(source="elf", rva=hex(address), bytes=ins.bytes.hex(),
                            instruction=(ins.mnemonic + " " + ins.op_str).rstrip()))
    qt = b["PREVIOUS"]["qt_number"]["OriginalQt"](elf)
    return (a, b, image, b["LEGACY"]["Image"](elf), qt), dict(sha256=digest, windows=windows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, help="execute offline original x86-64 instructions")
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--probe", type=Path, help="r3-boundary-probe linked to the current core")
    mode.add_argument("--cli", type=Path, help="run the real CLI against the archived original observations")
    parser.add_argument("--scratch", type=Path, help="required project-local scratch for CLI inputs")
    destination = parser.add_mutually_exclusive_group(required=True)
    destination.add_argument("--output", type=Path)
    destination.add_argument("--check", type=Path)
    args = parser.parse_args()
    if args.output and not args.elf or args.probe and not args.elf or args.cli and not args.scratch:
        parser.error("original collection requires --elf; CLI verification requires --scratch")
    previous = json.loads(args.check.read_bytes()) if args.check else None
    native, source = sources(args.elf) if args.elf else (None, None)
    binary = (args.probe or args.cli).resolve()
    records, total = {}, 0
    if args.cli:
        args.scratch.mkdir(parents=True, exist_ok=True)
        directory = tempfile.TemporaryDirectory(prefix="r6-z790-", dir=args.scratch)
    else:
        directory = None
    try:
        scratch = Path(directory.name) if directory else None
        for name, kind, doc, expected, executions in review_cases(native):
            if not native:
                expected = previous["cases"][name]["observed"]
            observed = compare(kind, doc, execute(binary, doc, kind, scratch, bool(args.cli)), expected)
            same(observed, expected, name)
            if name in records:
                raise ValueError(f"duplicate case {name}")
            records[name] = dict(kind=kind, original_calls=executions,
                                 capture_sha256=sha(json.dumps(doc, sort_keys=True).encode()), observed=observed)
            total += executions
    finally:
        if directory:
            directory.cleanup()
    if not native:
        same(records, previous["cases"], "archived public captures")
        print(f"{len(records)} Z790 CLI processes matched the original observations")
        return
    report = dict(schema="octool.r6.z790.adversarial.v1", platform="Z790", hardware_accessed=False,
                  source=source, counts=dict(original_scenarios=total, public_captures=len(records),
                                 expected_public_rejections=sum(r["kind"].endswith("-reject") for r in records.values())),
                  legacy_quirk=["z790_adl_zqcs_label_ignores_dram_type", "z790_adl_times_omits_three_stored_labels",
                                "z790_adl_mailbox_unconfirmed_value_printed", "z790_ratio_override_precedes_core_bounds",
                                "z790_ratio_bad_core_text_converts_to_zero", "z790_ratio_max_per_core_ignores_core_editor",
                                "z790_ratio_bulk_second_get_supplies_payload", "z790_ratio_short_read_copies_stack_suffix"],
                  scope="MMIO, mailbox and wrapper return data are synthetic. Known-stack paths run both the original "
                        "read wrapper and the original panel/report reader. Unseeded observations keep only the bits "
                        "shared by the two complementary original stack witnesses. For read=-1 the simulated open "
                        "and seek also fail; original code still calls seek/read/close with descriptor -1. "
                        "The captured override SET after a short operand retains the known forced bit even "
                        "when adjacent bits are unknown.",
                  cases=records)
    encoded = (json.dumps(report, indent=2) + "\n").encode()
    if args.output:
        args.output.write_bytes(encoded)
    elif args.check.read_bytes() != encoded:
        raise ValueError("archived Z790 adversarial report differs")
    print(json.dumps(report["counts"]))


if __name__ == "__main__":
    main()

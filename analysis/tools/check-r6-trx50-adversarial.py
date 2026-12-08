#!/usr/bin/env python3
"""Replay consecutive fallback TR5 actions, paged main-window operations and AMD SMB status rechecks."""
import argparse
from collections import Counter
from copy import deepcopy
import hashlib
import itertools
import json
from pathlib import Path
import runpy
import struct
import subprocess

from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from unicorn import UC_HOOK_CODE
from unicorn import x86_const


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
FIXTURES = ROOT / "analysis/fixtures"
A = runpy.run_path(str(HERE / "replay-r6-trx50-a.py"))
B = runpy.run_path(str(HERE / "replay-r6-trx50-b.py"))
CHECK_A = runpy.run_path(str(HERE / "check-r6-trx50-power.py"))
CHECK_B = runpy.run_path(str(HERE / "check-r6-trx50-fallback-vrm.py"))
AMD_RECHECK = "tr5_fallback_amd_status_recheck_reissues_transfer"
CONTROL = B["uname"]


def same(actual, expected, context):
    if actual != expected:
        raise ValueError(f"{context}: {actual!r} != {expected!r}")


def logical_hash(obj):
    return hashlib.sha256(json.dumps(obj, sort_keys=True, separators=(",", ":"),
                                      ensure_ascii=True).encode()).hexdigest()


def fixture(name):
    return json.loads((FIXTURES / ("r6-trx50-" + name + ".json")).read_bytes())


class AmdTransfer:
    """Run the original register-mode writer, its status helpers and bit extraction with simulated I/O."""
    def __init__(self, image, entry):
        self.entry = entry
        self.machine = A["Replay"]()
        for address, length in ((entry, 0x1a0), (0x232450, 0x39), (0x232520, 0x63), (0x4b32c0, 0x13)):
            self.machine.put(address, image.read(address, length))
        self.machine.put(A["PANEL"], bytes(0x100))
        for pc in (0xa7d530, 0x2323d0, 0x14c0a0):
            self.machine.hook(pc, self.external)
        for pc in (0x232540, 0x232560):
            self.machine.cpu.hook_add(UC_HOOK_CODE, self.status, begin=pc, end=pc)

    def status(self, _cpu, pc, _size, _user):
        caller = struct.unpack("<Q", self.machine.cpu.mem_read(self.reg("RSP"), 8))[0]
        self.phase = "pre" if pc == 0x232540 else "recheck" if caller in (0x232d86, 0x232c06) else "post"

    def reg(self, name):
        return self.machine.cpu.reg_read(getattr(x86_const, "UC_X86_REG_" + name))

    def external(self, cpu, pc, _size, _user):
        value = 0
        if pc == 0xa7d530:
            same(self.reg("RCX") & 255, 0, "original reads host status register")
            key = "pre" if self.phase == "pre" else "post"
            seq = self.samples[key]
            position = self.counts[key]
            self.counts[key] += 1
            if position >= len(seq):
                self.missing = self.phase
                cpu.emu_stop()
                return
            value = seq[position]
        elif pc == 0x2323d0:
            fields = [self.reg(key) & 255 for key in ("RSI", "RDX", "RCX", "R8")]
            self.registers.append(fields)
            if fields == [0, 15, 1, 4]:
                self.counts["attempt"] += 1
            if fields == [2, 1, 6, 6]:
                self.counts["launch"] += 1
        else:
            same(self.reg("RDI"), 1000, "original polling delay argument")
            self.counts["busy_delays" if self.phase == "pre" else "done_delays"] += 1
        cpu.reg_write(x86_const.UC_X86_REG_RAX, value)

    def run(self, pre, post, command, value):
        self.counts = Counter()
        self.registers = []
        self.samples = {"pre": pre, "post": post}
        self.phase, self.missing = None, None
        sp = A["STACK"] + 0xfc8
        cpu = self.machine.cpu
        cpu.mem_write(sp, A["u64"](A["STOP"]))
        for name, arg in (("RSP", sp), ("RDI", A["PANEL"]), ("RSI", 0x40),
                          ("RDX", command), ("RCX", value)):
            cpu.reg_write(getattr(x86_const, "UC_X86_REG_" + name), arg)
        cpu.emu_start(self.entry, A["STOP"], count=100000)
        if self.missing is None:
            same(self.reg("RIP"), A["STOP"], "original AMD SMB helper returned")
        payloads = []
        for event in self.registers:
            if event == [0, 15, 1, 4]:
                payloads.append([])
            else:
                payloads[-1].append(event)
        encoded = [[4, 64, 0, 7], [3, command, 0, 7], [5, value & 255, 0, 7]]
        if self.entry == B["AMD_WORD"]:
            encoded.append([6, (value >> 8) & 255, 0, 7])
        encoded.extend([[2, 3 if self.entry == B["AMD_WORD"] else 2, 2, 4], [2, 1, 6, 6]])
        for row in payloads:
            same(row, encoded, "reissued address, register, bytes and protocol")
        return dict(launches=self.counts["launch"], pre_reads=self.counts["pre"] - (self.missing == "pre"),
                    post_reads=self.counts["post"] - (self.missing in ("post", "recheck")),
                    busy_delays=self.counts["busy_delays"], done_delays=self.counts["done_delays"],
                    missing=self.missing, returned=self.reg("AL") if self.missing is None else None,
                    host_registers=self.registers)


def amd_trials(image):
    """Status inputs are raw host bytes. Bit zero is BUSY; bits [4:1] must equal exactly one."""
    trials = [
        ("stable", [0], [2, 2], 1, 1),
        ("recheck", [0, 0], [2, 4, 2, 2], 2, 1),
        ("recheck twice", [0, 0, 0], [0x23, 0x06, 0xe2, 0, 2, 2], 3, 1),
        ("late ready", [0], [0] * 19 + [2, 2], 1, 1),
        ("time budget expired on recheck", [0], [0] * 20 + [0x06], 1, 0),
        ("ready only on final check", [0], [0] * 20 + [0xe2], 1, 1),
        ("busy precondition persists", [0x81] * 21, [2, 2], 1, 1),
        ("remaining budget across launches", [0, 0], [0] * 19 + [2, 0, 0, 2], 2, 1),
        ("missing recheck after first done", [0], [2], 1, None),
        ("missing first completion", [0], [], 1, None),
        ("missing precondition after first launch", [0], [2, 0], 1, None),
        ("missing initial precondition", [], [], 0, None),
    ]
    records = []
    trials += [("twenty-five immediate rechecks", [0] * 26, [2, 0] * 25 + [2, 2], 26, 1),
               ("shared busy and completion delay budgets", [1] * 22, [0] * 19 + [2, 0, 0, 0], 2, 0)]
    for op, entry, command, value in (("page", B["AMD_PAGE"], 0, 1), ("word", B["AMD_WORD"], 0x46, 0)):
        helper = AmdTransfer(image, entry)
        for name, pre, post, launches, returned in trials:
            result = helper.run(pre, post, command, value)
            same((result["launches"], result["returned"]), (launches, returned), f"{op} {name}")
            records.append(dict(name=name, op=op, pre=pre, post=post, **result))
    return records


class AmdButton(B["Window"]):
    """Drive the raw helper at one real call made by the eight-edit slot."""
    def transfer(self, domain, op, address, command, value):
        if self.phase != "apply" or domain != "amd-smb" or op != self.trial["op"]:
            return super().transfer(domain, op, address, command, value)
        t = self.trial
        same(self.control, 11, "AMD raw helper was reached through the selected OCP field")
        self.raw_calls += 1
        raw = self.raw_helper.run(t["pre"], t["post"], command, value)
        same(raw["host_registers"], t["host_registers"], "slot submitted the expected command and value")
        device = (domain, address)
        page = self.pages[device]
        for i in range(raw["launches"]):
            accepted = i not in self.denied_launches
            if accepted and op == "page":
                self.pages[device] = page = value
            elif accepted:
                self.words[domain, address, page, command] = value
            self.launch_results.append([address, command, value, accepted, page])
        if raw["missing"] is not None:
            self.waiting = [self.control, domain, op, address, command]
            self.cpu.emu_stop()
            return 0
        self.events.append([self.control, domain, op, address, command, value,
                            any(item[3] for item in self.launch_results), page])
        return raw["returned"]


def execute_click(window, config, seed_pages, seed_words, mode):
    window.phase, window.refresh_calls, window.control = "apply", 0, None
    window.gates, window.conversions, window.messages, window.events = [], [], [], []
    window.waiting = None
    window.edits = config["edits"]
    window.refused = set(config["refused"])
    window.wait_before = config.get("wait_before")
    window.initial_page = config["initial_page"]
    window.pages, window.words, window.mode = dict(seed_pages), dict(seed_words), mode
    window.invoke(B["METACALL"], B["PANEL"], 0, 2)
    return dict(case=config["name"], gate_order=window.gates, value_sources=window.conversions,
                words=[[*k, v] for k, v in sorted(window.words.items())], wait=window.waiting,
                message=window.messages, final_ec_mode=window.mode, refresh_calls=window.refresh_calls,
                event_ids=list(range(len(window.events))), events=window.events)


def capture_click(config, pages, words, mode):
    cap = CHECK_B["capture"](config)
    args = cap["inputs"]
    args["initial_ec_mode"] = mode
    args["initial_pages"] = [dict(bus=k[0], address=k[1], page=v) for k, v in sorted(pages.items())]
    args["initial_words"] = [dict(bus=k[0], address=k[1], page=k[2], command=k[3], word=v)
                             for k, v in sorted(words.items())]
    return cap


def fallback_sequences(image, elf):
    captures, rows, summaries = [], [], []
    window = B["Window"](elf)
    constructor_count = 0
    for n, probes in enumerate(itertools.product((False, True), repeat=3)):
        sixc, p88, pa0 = probes
        addresses = [0x88, 0xa0, 0x84, 0x90, 0x6c, 0x80]
        pages = {("ec-smb", a): (i + n) % 2 for i, a in enumerate(addresses)}
        pages["amd-smb", 0x40] = n % 2
        words = {(bus, addr, page, cmd): (0xc81b + n * 9 + page * 57 + i * 27) & 0xffff
                 for i, (bus, addr) in enumerate(pages) for page in (0, 1) for cmd in (0x28, 0x46)}
        mode = 165 - n
        start = dict(probes=probes, edits=B["DEFAULT_EDITS"], d2=bool(n % 2))
        state = window.construct(start)
        constructor_count += 1
        same(state["supply_addresses"][:2], [0x88 if p88 else 0x84, 0xa0 if pa0 else 0x90],
             "original full constructor chooses its two voltage controllers independently")
        previous = {name: "old " + name for name in A["SLOTS"].values()}
        examples = []
        for step in (0, 1):
            edits = (["2", "3", "65535", str(0x80000000 + n), "7", "13", "4", "65537"] if step == 0
                     else ["", "8", str(0xffff0001 + n), "4294967295", str(2 + n % 6), "", "1", "3"])
            config = dict(probes=probes, edits=edits, name=f"chain {n} button {step}", initial_page=n % 2,
                          refused=([0, 5, 13, 23] if step == 0 else [2, 5, 15]))
            if step == 1 and n % 3 == 0:
                config["wait_before"] = (9, 17, 20)[n // 3]
            cap = capture_click(config, pages, words, mode)
            click = execute_click(window, config, pages, words, mode)
            captures.append(cap)
            rows.append(("click", click))
            pages, words, mode = dict(window.pages), dict(window.words), window.mode
            examples.append(dict(edit_13=edits[4], edit_15=edits[6], source_for_15=next(
                (v for f, v in click["value_sources"] if f == 15), None), wait=click["wait"],
                words_sha256=logical_hash(click["words"]), reaches_refresh=click["refresh_calls"]))
            if not click["refresh_calls"]:
                continue
            # Transfer the actual selected pages and device words into the separately executed refresh.
            cfg = dict(probe6c=sixc, probe88=p88, probea0=pa0, flag=0,
                       initial_pages={f"{addr:02x}": v for (bus, addr), v in pages.items() if bus == "ec-smb"},
                       words={f"{addr:02x}": [words["ec-smb", addr, j, 0x28] for j in (0, 1)]
                              for addr in (0x88, 0xa0)},
                       reply=A["payload"]((101, 102, 4095)[n % 3], (0, 128)[step], n))
            ready = [50, 50, 51, 50, 0] if step == 0 else [49, 52, 0]
            cfg.update(busy={"vcore/request": ready, "offset/reply": ready, "ll88p0/select": ready,
                             "lla0p0/word": ready}, refuse={"ll88p0/select": [1, 2], "lla0p0/select": [1]})
            if step == 1 and n % 2:
                cfg["wait"] = "lla0p0/word/1"
            pnl = A["PowerPanel"](image, cfg)
            pnl.ec[4, 0] = mode
            refresh = pnl.execute()
            # Native setters update only controls reached in the second refresh; preserve the prior actual UI values.
            for name in refresh["visible"]:
                if name not in pnl.state:
                    refresh["visible"][name] = previous[name]
            cap = fixture("fallback-power")
            cap["inputs"].update(probe_6c=sixc, probe_88=p88, probe_a0=pa0, alternate_loadline_readback=73,
                                 prior_display=dict(previous), initial_ec_mode=mode)
            for key in ("initial_pages", "words", "reply", "busy", "refuse", "wait"):
                if key in cfg:
                    cap["inputs"][key] = cfg[key]
            captures.append(cap)
            rows.append(("power", refresh))
            previous = {k: str(v).lower() if isinstance(v, bool) else v for k, v in refresh["visible"].items()}
            pages.update({("ec-smb", addr): page for addr, page in pnl.pages.items()})
            mode = refresh["final_ec_mode"]
            examples[-1].update(power_outcome=refresh["outcome"], published=dict(previous),
                                phase_samples=[f for f in refresh["frames"] if f["op"] == "vcore/request"])
        summaries.append(dict(probes=list(probes), steps=examples))
    return captures, rows, summaries, constructor_count



def main_sequences(elf):
    fixture_data, constants, _ = A["LOADLINE"]["source"](elf)
    captures, rows = [], []
    group = []
    names = dict(zip(A["LOADLINE"]["FULL"]["NAMES"], A["LOADLINE"]["FULL"]["OFFSETS"]))
    for alt, denied, pending in itertools.product((False, True), repeat=3):
        targets = ["ac", "b0"] if alt else ["88", "a0"]
        words = [[0xc8e0, 0xc88b], [0xc8c3, 0xc86f]]
        pages = [1, 1]
        sequence = []
        for stage, edits in enumerate((("7", "2"), ("3", "8"))):
            schedule = dict(pages=pages.copy(), words=deepcopy(words),
                            busy={"w0/page": [50, 50, 51], "w1/word": [50, 52],
                                  "r1/page": [50, 50, 0], "r0/word": [50, 51]},
                            refuse={"w0/page": [1, 2, 3] if denied else [1],
                                    "w1/word": [1], "r0/page": [1] if stage == 0 else [],
                                    "r1/page": [1, 2, 3] if denied else [1, 2]})
            if pending and stage == 1:
                schedule["wait"] = "r1/word/high"
            settings = {**A["LOADLINE"]["FULL"]["SAMPLE"], "d2_present": True, "alt_vrm": alt,
                        "loadline_words": [v[0] for v in words], "fields": dict(zip((0x1c0, 0x1c8), edits)), "reject": []}
            panel = A["PagedApply"](fixture_data, constants, settings, schedule)
            panel.click()
            cap = fixture("mb2-paged-apply")
            args = cap["inputs"]
            args.update(words=dict(zip(targets, deepcopy(words))), initial_pages=dict(zip(targets, pages)),
                        edits=dict(zip(("lineEdit_8", "lineEdit_13"), edits)), refuse=schedule["refuse"],
                        busy=schedule["busy"], probe_status=0 if alt else 1)
            if "wait" in schedule:
                args["wait"] = schedule["wait"]
            captures.append(cap)
            before = dict(words=deepcopy(words), pages=pages.copy())
            words = deepcopy(panel.word_pages)
            pages = panel.target_pages.copy()
            text = [panel.values[names[key]] for key in ("label_20", "label_27")]
            rows.append(("main", dict(targets=targets.copy(), words=deepcopy(words), pages=pages.copy(),
                                      frames=panel.issues, labels=text, mode=panel.mode_at_notice,
                                      result="waiting " + schedule["wait"] if "wait" in schedule else "returned")))
            sequence.append(dict(stage=stage, edits=list(edits), before=before, pages=pages.copy(),
                                 words=deepcopy(words), labels=text, outcome=panel.outcome,
                                 gate_at_notice=panel.mode_at_notice,
                                 frame_digest=logical_hash(panel.issues)))
        group.append(dict(alternate=alt, deny_page=denied, stop_at_second_high_byte=pending, stages=sequence))
    return captures, rows, group


def amd_captures(elf, image, trials):
    caps, rows = [], []
    window = AmdButton(elf)
    config = dict(name="amd OCP status", probes=[True, False, False], edits=["", "", "", "4294967295", "", "", "", ""],
                  initial_page=1, refused=[])
    window.construct(config)
    seeded_pages = {("amd-smb", 0x40): 0}
    seeded_words = {("amd-smb", 0x40, 0, 0x46): 0xa1b2, ("amd-smb", 0x40, 1, 0x46): 0xc3d4}
    for t in trials:
        cap = fixture("fallback-vrm-apply")
        args = cap["inputs"]
        args["probe_6c"] = True
        args["edits"] = {CONTROL(field): "4294967295" if field == 11 else "" for field in B["FIELDS"]}
        args["initial_pages"] = [dict(bus="amd-smb", address=0x40, page=0)]
        args["initial_words"] = [dict(bus=bus, address=address, page=page, command=command, word=word)
                                 for (bus, address, page, command), word in seeded_words.items()]
        status = {"busy_raw": t["pre"], "done_raw": t["post"]}
        if t["name"] == "recheck twice":
            status["refused_launches"] = [0, 1]
        if t["name"] in ("stable", "missing first completion"):
            status["refused_launches"] = [0]
        args["amd_status"] = {"lineEdit_11": {t["op"]: status}}
        state = {None: "ready" if t["returned"] else "timeout", "pre": "pending-busy", "post": "pending-done",
                 "recheck": "pending-recheck"}[t["missing"]]
        window.trial = t
        window.raw_calls = 0
        window.denied_launches = set(status.get("refused_launches", []))
        window.launch_results = []
        window.raw_helper = AmdTransfer(image, B["AMD_PAGE"] if t["op"] == "page" else B["AMD_WORD"])
        clicked = execute_click(window, config, seeded_pages, seeded_words, B["INITIAL_MODE"])
        same(window.raw_calls, 1, "actual OCP button entered exactly one selected logical helper")
        same(clicked["refresh_calls"], int(t["missing"] is None), "actual button's post-helper refresh call")
        same(bool(clicked["message"]), t["missing"] is None, "actual button's post-helper notice")
        rows.append(("amd", dict(key="amd_lineEdit_11_" + t["op"], launches=t["launches"],
                                 busy_reads=t["pre_reads"], done_reads=t["post_reads"],
                                 busy_delays=t["busy_delays"], done_delays=t["done_delays"], state=state,
                                 issued=window.launch_results, words=clicked["words"],
                                 modal=bool(clicked["message"]), dispatch=clicked["refresh_calls"])))
        caps.append(cap)
    return caps, rows


def check_product(group, expectation, row):
    error = row["error"]
    if group == "invalid":
        same(error, -22, "invalid capture")
        return 0
    same(error, 0, (group, expectation.get("key")))
    same(row["panel"], "tr5_mb2" if group == "main" else "tr5_mb", group)
    fields = [[f[0], label, f[1], f[2]] for f, label in zip(row["fields"], row["labels"])]
    by_key = {f[0]: f for f in fields}
    value = {k: f[3] for k, f in by_key.items()}
    same(len(by_key), len(fields), group + " field identities")
    if group == "click":
        events = expectation["events"]
        CHECK_B["check_click"](expectation, fields, events)
        return len(events)
    if group == "amd":
        base = expectation["key"]
        for part in ("launches", "busy_reads", "done_reads", "busy_delays", "done_delays"):
            same(int(value[base + "_" + part]), expectation[part], (base, part))
        key = base + "_state"
        same(by_key[key][2], expectation["state"], (base, "final return or missing raw register"))
        launches = [f for f in fields if f[0].startswith(base + "_launch_")]
        same(len(launches), expectation["launches"], "visible per-launch records")
        for i, (port, command, word, accepted, page) in enumerate(expectation["issued"]):
            same(launches[i][0], base + "_launch_" + str(i), "chronological issuance")
            same(launches[i][2:], [f"0x{port:02x} 0x{command:02x} 0x{word:04x}",
                                   ("Accepted" if accepted else "Rejected") + ", page " + str(page)],
                 "issued register, raw word and resulting page")
        for bus, addr, page, command, physical in expectation["words"]:
            same(int(value[f"word_{bus}_{addr:02x}_{page}_{command:02x}"]), physical, "retained physical word")
        same("messageBox" in value, expectation["modal"], "post-helper modal")
        same(int(by_key["refresh_dispatch"][2]), expectation["dispatch"], "post-helper dispatch")
        return expectation["launches"]
    frames, events = CHECK_A["decode_frames"](fields)
    same(frames, expectation["frames"], group + " original ordered transfers")
    if group == "power":
        same(events, expectation["events"], "original gate/ABI events")
        same(value["power_outcome"], expectation["outcome"], "full or interrupted refresh")
        same(int(value["power_ec_mode"]), expectation["final_ec_mode"], "fallback EC restored value")
        for key, v in expectation["visible"].items():
            same(value[key], str(v).lower() if isinstance(v, bool) else v, ("fallback setter", key))
    else:
        same(value["power_outcome"], expectation["result"], "mb2 power capture outcome")
        same([value[k] for k in ("label_20", "label_27")], expectation["labels"], "main paired labels")
        same(by_key["pushButton_2"][2:], ["EC mode " + str(expectation["mode"]), "Applied!"], "modal order")
        for i, addr in enumerate(expectation["targets"]):
            same(int(value["page_" + addr]), expectation["pages"][i], ("main selected page", addr))
            same([int(value[f"word_{addr}_{p}"]) for p in (0, 1)], expectation["words"][i], ("both words", addr))
    return len(frames)


def instruction_windows(image):
    addresses = (0x9c84be, 0x9c84ce, 0x9c8725, 0x9c888e, 0x9c88e2, 0x235a88, 0x235aa6, 0x235aaf,
                 0x232c9b, 0x232cc5, 0x232d75, 0x232d81, 0x232d8d, 0x232b2d, 0x232bf5, 0x232c01, 0x232c0d,
                 0x232466, 0x232480, 0x232482, 0x23254e, 0x232574, 0x232579, 0x23257b,
                 0x9c64b3, 0x9c64bf, 0x9c660e, 0x9c6668, 0x3a42e8, 0x3a48c3,
                 0x9cf7ab, 0x9cf914, 0x3ad739)
    dis = Cs(CS_ARCH_X86, CS_MODE_64)
    result = []
    for address in addresses:
        ins = next(dis.disasm(image.read(address, 15), address, count=1))
        result.append(dict(source="elf", rva=hex(address), bytes=ins.bytes.hex(),
                           instruction=f"{ins.mnemonic} {ins.op_str}".rstrip()))
    return result


def investigate(elf, probe):
    image = A["Image"](elf, A["COMMON"]["ELF_SHA"])
    captures, rows, sequence, constructors = fallback_sequences(image, elf)
    main_caps, main_rows, main_sequence = main_sequences(elf)
    captures.extend(main_caps)
    rows.extend(main_rows)
    trials = amd_trials(image)
    raw_caps, raw_rows = amd_captures(elf, image, trials)
    captures.extend(raw_caps)
    rows.extend(raw_rows)
    # Interleave captures for this Linux-only entry and rejected Windows captures in one C++ process.
    for i, cap in enumerate((captures[0], main_caps[0], raw_caps[-1])):
        invalid = dict(cap, inputs=dict(cap["inputs"], source="windows"))
        captures.extend([invalid, deepcopy(cap)])
        rows.extend([("invalid", {}), [rows[0], main_rows[0], raw_rows[-1]][i]])
    request = "".join(json.dumps(c, ensure_ascii=True, separators=(",", ":")) + "\n" for c in captures)
    run = subprocess.run([str(probe.resolve())], input=request, text=True, capture_output=True, timeout=45, check=True)
    observed = [json.loads(line) for line in run.stdout.splitlines()]
    same(len(observed), len(captures), "single-process public responses")
    totals, field_counts = Counter(), Counter()
    for (group, expected), result in zip(rows, observed):
        totals[group] += 1
        field_counts[group] += check_product(group, expected, result)
    native_counts = dict(fallback_constructor_scenarios=constructors, fallback_clicks=16,
                         fallback_refreshes=totals["power"], main_window_clicks=len(main_caps),
                         amd_status_primitive_runs=len(trials), amd_status_button_scenarios=len(raw_caps))
    return dict(schema="octool.r6.trx50.adversarial.v1", platform="TRX50", hardware_accessed=False,
                source_elf_sha256=A["COMMON"]["ELF_SHA"], instruction_windows=instruction_windows(image),
                original_replays=sum(native_counts.values()), original_counts=native_counts,
                public_captures=len(captures), public_input_counts=dict(totals),
                matched_ordered_frames_or_launches=dict(field_counts), independent_sequences=len(sequence)+len(main_sequence),
                same_process=True, probe_source="analysis/tools/r6-workstation-boundary-probe.cpp",
                public_inputs_sha256=logical_hash(captures), public_results_sha256=logical_hash(observed),
                legacy_quirk=[AMD_RECHECK, *B["QUIRKS"], A["PAIR_DISPLAY"], A["OLD_PAGE_WRITE"],
                              "tr5_loadline_restore_forces_ec_mode_two"],
                new_legacy_quirk=[AMD_RECHECK], fallback_sequences=sequence, main_window_sequences=main_sequence,
                amd_status_samples=trials,
                amd_button_results=[dict(sample=t["name"], operation=t["op"], issued=e["issued"], stored_words=e["words"])
                                    for t, (_, e) in zip(trials, raw_rows)],
                reproduce=["python", "analysis/tools/check-r6-trx50-adversarial.py", "--elf", "<pinned original ELF>",
                           "--probe", "<compiled r6-workstation-boundary-probe>", "--check",
                           "docs/validation/r6-trx50-adversarial.json"],
                scope="Each fallback constructor runs once per probe combination. The eight-edit original retains "
                      "its simulated device registers across clicks. A separate original refresh instance receives "
                      "those pages and words at its call boundary. Remaining telemetry, the clock values and 0x40 "
                      "load-line callback are controlled inputs. The main window is reopened with the previous "
                      "physical pages for each independent sample. AMD samples execute the register-mode bodies "
                      "(object +0x58 == 0), original status predicates and bit mask; host reads, register field "
                      "writes and sleeps are simulated. The 0x58 == 1 transport is outside this comparison.",
                r7="Trace the Linux mode-one AMD transport and the PE fallback UI, then compare their status and "
                   "register completion behavior with the ordinary register-mode reader.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, required=True)
    parser.add_argument("--probe", type=Path, required=True, help="compiled r6-workstation-boundary-probe")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--output", type=Path)
    mode.add_argument("--check", type=Path)
    args = parser.parse_args()
    report = investigate(args.elf, args.probe)
    data = (json.dumps(report, indent=2) + "\n").encode()
    if args.output:
        args.output.write_bytes(data)
    if args.check:
        same(data == args.check.read_bytes(), True, "archived capture/trace agreement")
    print(f"{report['original_replays']} original cases; {report['public_captures']} same-process public captures")


if __name__ == "__main__":
    main()

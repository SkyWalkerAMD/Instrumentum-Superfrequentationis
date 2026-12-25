#!/usr/bin/env python3
"""Offline R8 inventory. Needs pyelftools, pefile (Qt reader), Capstone 5, Unicorn 2. No target execution."""

import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
import hashlib
import io
import json
from pathlib import Path
import re
import runpy
import struct
import xml.etree.ElementTree as ET
from zipfile import ZipFile

from capstone import Cs, CS_ARCH_X86, CS_MODE_64, CS_GRP_BRANCH_RELATIVE
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_REG_RIP
from elftools.elf.elffile import ELFFile


ROOT = Path(__file__).resolve().parents[2]
REPORTS = ROOT / "docs/validation"
ARCHIVE = ROOT / "dist/octool-linux.zip"
ARCHIVE_SHA = "02fd2ae0534c86aed23cb5470fb2520b0772f4421c6ed1c966665d171313b53b"
OLD = "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10"
NEW = "75c193b7cff684d8ccfb5550fbfa66acbebccf036fee338dfb1ee3529f34b5d6"
MODULES = ["peter_kernel_old.ko", "peter_kernel.ko", "peter_kernel_new.ko"]
QT_STRINGS = runpy.run_path(str(Path(__file__).with_name("qt-meta-inventory.py")))["strings_at"]


def sha(data):
    return hashlib.sha256(data).hexdigest()


def read(name):
    return json.loads((REPORTS / (name + ".json")).read_text(encoding="utf-8"))


def check(ok, message):
    if not ok:
        raise ValueError(message)


def elf64(data, kind):
    elf = ELFFile(io.BytesIO(data))
    check(elf["e_type"] == kind and elf["e_machine"] == "EM_X86_64" and
          elf.little_endian and elf.elfclass == 64, "unexpected ELF")
    return elf


def qt_table(strings, raw):
    revision, name, _, _, count, start = struct.unpack_from("<6I", raw)
    check(revision in (7, 8) and name == 0 and start + 5 * count <= len(raw) // 4,
          "bad Qt5 descriptor for " + strings[0])
    rows = []
    for ordinal in range(count):
        index, argc, _, _, flags = struct.unpack_from("<5I", raw, 4 * (start + 5 * ordinal))
        rows.append([strings[index], argc, ("method", "signal", "slot", "ctor")[(flags >> 2) & 3]])
    return rows


class Program:
    def __init__(self, data):
        self.name = "elf"
        self.data = data
        elf = elf64(data, "ET_DYN")
        self.names = defaultdict(list)
        self.at = defaultdict(list)
        self.qt = {}
        strings, tables = {}, {}
        sections = list(elf.iter_sections())
        addresses = set()
        for s in elf.get_section_by_name(".symtab").iter_symbols():
            index = s["st_shndx"]
            if not isinstance(index, int):
                continue
            name, addr, size = s.name, s["st_value"], s["st_size"]
            sec = sections[index]
            pos = sec["sh_offset"] + addr - sec["sh_addr"]
            if s["st_info"]["type"] == "STT_FUNC" and addr:
                addresses.add(addr)
                check(not size or (sec["sh_type"] != "SHT_NOBITS" and
                      sec["sh_addr"] <= addr <= sec["sh_addr"] + sec["sh_size"] - size), name)
                digest = sha(data[pos:pos + size]) if size else None
                self.names[name].append((addr, size, digest))
                self.at[addr].append(name)
            elif "qt_meta_stringdata_" in name:
                entry = QT_STRINGS(data, pos)
                if entry:
                    strings[name.split("qt_meta_stringdata_", 1)[1]] = entry["strings"]
            elif "qt_meta_data_" in name:
                tables[name.split("qt_meta_data_", 1)[1]] = data[pos:pos + size]
        for key, values in strings.items():
            check(values[0] not in self.qt, values[0])
            raw = tables.get(key)
            self.qt[values[0]] = (values, raw, qt_table(values, raw) if raw else None)
        for values in self.names.values():
            values.sort()
        self.text = elf.get_section_by_name(".text")
        self.loads = [(seg["p_vaddr"], seg["p_filesz"], seg["p_offset"]) for seg in elf.iter_segments()
                      if seg["p_type"] == "PT_LOAD"]
        plt = elf.get_section_by_name(".plt.sec") or elf.get_section_by_name(".plt")
        dyn = elf.get_section_by_name(".dynsym")
        self.allocate, = [plt["sh_addr"] + 16 * (i + int(plt.name == ".plt")) for i, r in
                          enumerate(elf.get_section_by_name(".rela.plt").iter_relocations())
                          if dyn.get_symbol(r["r_info_sym"]).name == "_Znwm"]
        self.needed = sorted(t.needed for t in elf.get_section_by_name(".dynamic").iter_tags("DT_NEEDED"))
        self.imports = {s.name for s in elf.get_section_by_name(".dynsym").iter_symbols()
                        if s["st_shndx"] == "SHN_UNDEF" and s.name}
        self.stats = dict(bytes=len(data), sha256=sha(data),
                          build_id=next(elf.get_section_by_name(".note.gnu.build-id").iter_notes())["n_desc"],
                          entry=hex(elf["e_entry"]), distinct_function_addresses=len(addresses),
                          distinct_function_names=len(self.names), needed=self.needed,
                          search_paths=[t.rpath if t.entry.d_tag == "DT_RPATH" else t.runpath
                                        for t in elf.get_section_by_name(".dynamic").iter_tags()
                                        if t.entry.d_tag in ("DT_RPATH", "DT_RUNPATH")],
                          sections={k: sha(elf.get_section_by_name(k).data()) for k in (".text", ".rodata")},
                          qt_classes=len(self.qt), qt_no_table=sorted(k for k, v in self.qt.items() if v[2] is None),
                          qt_kinds=dict(Counter(m[2] for v in self.qt.values() for m in (v[2] or []))))

    def read(self, addr, size):
        for base, length, off in self.loads:
            if base <= addr and addr + size <= base + length:
                start = off + addr - base
                return self.data[start:start + size]
        raise ValueError("not file-backed: " + hex(addr))

    def direct_edges(self, focus):
        """Validate .text rel32 candidates by decoding from the enclosing function entry."""
        targets = {addr for name in focus for addr, _, _ in self.names.get(name, [])}
        sizes = {a: max(size for name in names for addr, size, _ in self.names[name] if addr == a)
                 for a, names in self.at.items()}
        starts = sorted(a for a in sizes if sizes[a])
        base, data = self.text["sh_addr"], self.text.data()
        decoder = Cs(CS_ARCH_X86, CS_MODE_64)
        edges, cache = [], {}
        for match in re.finditer(b"[\xe8\xe9]", data):
            pos = match.start()
            if pos + 5 > len(data):
                continue
            dest = base + pos + 5 + struct.unpack_from("<i", data, pos + 1)[0]
            if dest not in targets:
                continue
            site = base + pos
            i = bisect_right(starts, site) - 1
            if i < 0 or site + 5 > starts[i] + sizes[starts[i]]:
                continue
            start = starts[i]
            if start not in cache:
                body = data[start - base:start - base + sizes[start]]
                cache[start] = {a: op for a, n, op, _ in decoder.disasm_lite(body, start)
                                if n == 5 and op in ("call", "jmp")}
            if site in cache[start]:
                edges.append([sorted(self.at[start]), hex(site), cache[start][site],
                              sorted(self.at[dest]), hex(dest)])
        return edges


def relation(old, new, name):
    if name not in old.names:
        return "new_only"
    if name not in new.names:
        return "old_only"
    left, right = old.names[name], new.names[name]
    if any(not size for _, size, _ in left + right):
        return "unsized"
    return "same_raw" if Counter(x[2] for x in left) == Counter(x[2] for x in right) else "different_raw"


def qt_delta(old, new):
    common = old.qt.keys() & new.qt.keys()
    same = sorted(n for n in common if old.qt[n][:2] == new.qt[n][:2])
    changed = sorted(common - set(same))
    added = sorted(new.qt.keys() - common)
    removed = sorted(old.qt.keys() - common)
    return dict(added=added, removed=removed, same_strings_and_table=len(same),
                changed_strings_or_table=changed,
                method_columns=["name", "argc", "kind"],
                method_index="zero-based position in class array, null if no matching descriptor",
                old_removed_or_changed={n: old.qt[n][2] for n in removed + changed},
                new_classes={n: new.qt[n][2] for n in sorted(new.qt)})


def program_delta(old, new, symbols):
    names = sorted(old.names.keys() | new.names.keys())
    states = {n: relation(old, new, n) for n in names}
    if symbols:
        with symbols.open("w", encoding="utf-8", newline="\n") as stream:
            for name in names:
                stream.write(json.dumps([name, states[name], old.names.get(name), new.names.get(name)]) + "\n")
    added = {k: [hex(a) for a, _, _ in new.names[k]] for k in names if states[k] == "new_only"}
    removed = {k: [hex(a) for a, _, _ in old.names[k]] for k in names if states[k] == "old_only"}
    return dict(old=old.stats, new=new.stats, needed_added=sorted(set(new.needed) - set(old.needed)),
                needed_removed=sorted(set(old.needed) - set(new.needed)),
                imports_added=sorted(new.imports - old.imports), imports_removed=sorted(old.imports - new.imports),
                by_defined_symbol_name=dict(Counter(states.values())), added=added, removed=removed,
                edge_columns=["caller_symbols", "site", "operation", "callee_symbols", "destination"],
                edge_scope="Direct rel32 edges to edition-only function addresses, linear decode, not runtime reachability",
                old_edges=old.direct_edges(removed), new_edges=new.direct_edges(added))


def replay_setup(old, program):
    """Use only R7 Qt mocks. Resolve the new image's calls by symbol, never run a native binary."""
    mock = runpy.run_path(str(Path(__file__).with_name("replay-r7-global-init.py")))
    spans = {}
    for label, (address, _) in mock["SPANS"]["elf"].items():
        if label in ("setupUi", "retranslateUi"):
            symbol, = old.at[address]
            (addr, size, _), = program.names[symbol]
            spans[label] = (addr, addr + size)
    calls = {}
    for addr, kind in mock["ELF_CALLS"].items():
        if kind == "allocate":
            target = program.allocate
        else:
            matches = {entry[0] for name in old.at[addr] for entry in program.names.get(name, [])}
            check(len(matches) == 1, kind)
            target, = matches
        calls[target] = kind
    # run_path provides fresh dictionaries; do not modify the pinned R7 script or original inputs.
    mock["SPANS"]["elf"] = spans
    mock["ELF_CALLS"].clear()
    mock["ELF_CALLS"].update(calls)
    harness = mock["Program"](program)
    run = mock["Run"](harness)
    ui = run.alloc(0x400)
    run.setreg("RDI", ui)
    run.setreg("RSI", mock["WINDOW"])
    run.execute("setupUi", mock["STOP"])
    owners = defaultdict(list)
    for parent, members in run.members.items():
        for obj in members:
            owners[obj].append(run.names[parent])
    menus = {run.names[obj]: {"title": run.texts[obj], "actions": [run.names[i] for i in run.members[obj]]}
             for obj, kind in run.kinds.items() if kind == "menu"}
    actions = {}
    for offset in range(0, 0x400, 8):
        obj = run.readq(ui + offset)
        if run.kinds.get(obj) == "action":
            row = dict(text=run.texts[obj], owners=owners[obj], ui_offset=hex(offset))
            if obj in run.object_points:
                row["font_points"] = run.object_points[obj]
            actions[run.names[obj]] = row
    check(len(actions) == list(run.kinds.values()).count("action"), "unmapped action")
    return dict(spans=harness.evidence, steps=dict(run.counts), events=run.events, menus=menus,
                constructed=len(actions), attached=sum(bool(v["owners"]) for v in actions.values()),
                actions=actions)


def setup_delta(old, new):
    baseline = read("r7-global-init-rea")["editions"]["elf"]["initial_setup"]
    left, right = replay_setup(old, old), replay_setup(old, new)
    for key in ("menus", "actions"):
        check(left[key] == baseline[key], "old setup mismatch " + key)
    slots = {row[0] for row in new.qt["MainWindow"][2] if row[2] == "slot"}
    return dict(scope="Synthetic Qt calls during setup and translation only, before vendor filtering",
                old={k: v for k, v in left.items() if k not in ("menus", "actions")}, new=right,
                menu_order_and_titles_equal=left["menus"] == right["menus"],
                action_deltas={k: [left["actions"].get(k), right["actions"].get(k)]
                               for k in sorted(left["actions"].keys() | right["actions"].keys())
                               if left["actions"].get(k) != right["actions"].get(k)},
                attached_without_named_slot=sorted(k for k, v in right["actions"].items()
                                                   if v["owners"] and "on_" + k + "_triggered" not in slots))



def route_details(program, symbol):
    (addr, size, _), = program.names[symbol]
    code = program.read(addr, size)
    normalized = bytearray(code)
    decoder = Cs(CS_ARCH_X86, CS_MODE_64)
    decoder.detail = True
    targets = []
    end = addr
    for ins in decoder.disasm(code, addr):
        end = ins.address + ins.size
        pos = ins.address - addr
        if ins.group(CS_GRP_BRANCH_RELATIVE):
            normalized[pos + ins.imm_offset:pos + ins.imm_offset + ins.imm_size] = bytes(ins.imm_size)
            if ins.mnemonic in ("jmp", "call") and ins.operands[0].type == X86_OP_IMM:
                target = ins.operands[0].imm
                if not addr <= target < addr + size:
                    targets.append([hex(ins.address), hex(target), sorted(program.at.get(target, []))])
        if any(op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP for op in ins.operands):
            normalized[pos + ins.disp_offset:pos + ins.disp_offset + ins.disp_size] = bytes(ins.disp_size)
    check(end == addr + size and len(normalized) == size, symbol)
    return [hex(addr), size, sha(normalized), targets]


def routes(old, new, setup):
    rows = {}
    for action in sorted(setup["new"]["actions"]):
        slot = "on_" + action + "_triggered"
        prefix = "_ZN10MainWindow" + str(len(slot)) + slot + "E"
        symbols = [k for k in old.names.keys() | new.names.keys() if k.startswith(prefix) and "." not in k]
        if not symbols:
            rows[action] = None
            continue
        name, = symbols
        rows[action] = [name, route_details(old, name), route_details(new, name)]
    mailbox = {}
    for f in read("legacy-mailbox-analysis")["gui"]["selected_functions"]:
        name = f["symbols"][0]
        mailbox[name] = [route_details(old, name), route_details(new, name)]
    return dict(scope="Only named handler bodies and 13 mailbox functions. Mask relative branch immediates "
                      "and RIP displacements. Matching hashes do not compare targets, globals or callees.",
                body_columns=["VA", "size", "masked_sha256", "direct_external_edges"],
                edge_columns=["site", "destination", "defined_symbols"],
                action_columns=["symbol", "old_body", "new_body"], actions=rows,
                mailbox_columns=["old_body", "new_body"], mailbox=mailbox)


def board_probes(program):
    """Start inside the new handlers. Mock upstream answers and stop before widget constructors."""
    from unicorn import Uc, UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64
    from unicorn.x86_const import (UC_X86_REG_RAX, UC_X86_REG_RBP, UC_X86_REG_RIP,
                                  UC_X86_REG_RSI, UC_X86_REG_RSP)

    halo = 0x1ca3501
    targets = {0x90f9a2: "gpt_mb", 0x907183: "nvl_mb2", 0x9071c3: "nvl_mb3",
               0x9072a4: "nvl_mb3", 0x90723c: "nvl_mb"}
    cases = []
    for kind, inputs, expected in [
            ("amd", [0, 1], ["not_AMD", None]), ("amd", [1, 0], ["board_lookup", None]),
            ("amd", [1, 1], ["gpt_mb", None]),
            ("nvl", [True, 1, 0x17], ["nvl_mb2", None]),
            ("nvl", [False, 1, 0x17], ["nvl_mb3", 3]),
            ("nvl", [False, 0, 0x17], ["nvl_mb3", 0]),
            ("nvl", [False, 0, 0x16], ["nvl_mb", None])]:
        amd = kind == "amd"
        start, end = (0x90f8c2, 0x90f9f8) if amd else (0x90716b, 0x9072a9)
        code = program.read(start, end - start)
        cpu = Uc(UC_ARCH_X86, UC_MODE_64)
        cpu.mem_map(start & ~4095, 4096)
        cpu.mem_write(start, code)
        cpu.mem_map(halo & ~4095, 4096)
        cpu.reg_write(UC_X86_REG_RSP, 0x50000800)
        if amd:
            cpu.mem_write(halo, bytes([inputs[1]]))
        else:
            cpu.reg_write(UC_X86_REG_RBP, 0 if inputs[0] else 0xffffffffffffffff)
        events = []
        result = []
        stubs = {0x90f8c2: (0x4ca6e0, inputs[0]), 0x907196: (0x4c7b70, 0),
                 0x9071a3: (0x4ca470, inputs[1]), 0x907220: (0x44b9e0, inputs[-1])}

        def step(uc, pc, size, _):
            if pc in (0x90f9f8, 0x90f8e7):
                result.extend(["not_AMD" if pc == 0x90f9f8 else "board_lookup", None])
                uc.emu_stop()
                return
            check(start <= pc < end, hex(pc))
            if code[pc - start] != 0xe8:
                return
            dest = pc + 5 + struct.unpack_from("<i", code, pc - start + 1)[0]
            check(size == 5, hex(pc))
            if pc in targets:
                cls = targets[pc]
                check(any(cls + "C1" in n for n in program.at[dest]), cls)
                result.extend([cls, uc.reg_read(UC_X86_REG_RSI) if cls == "nvl_mb3" else None])
                uc.emu_stop()
                return
            if dest == program.allocate:
                answer = 0x50001000
            else:
                target, answer = stubs[pc]
                check(dest == target, hex(pc))
                if pc == 0x9071a3:
                    check(uc.reg_read(UC_X86_REG_RSI) == 0x20, "NVL address argument")
                events.append([hex(pc), hex(dest), answer])
            uc.reg_write(UC_X86_REG_RAX, answer)
            uc.reg_write(UC_X86_REG_RIP, pc + size)

        cpu.hook_add(UC_HOOK_CODE, step)
        cpu.emu_start(start, 0, count=80)
        check(result == expected, (kind, inputs, result))
        if not amd:
            expected_calls = [] if inputs[0] else ["0x907196", "0x9071a3"] + ([] if inputs[1] else ["0x907220"])
            check([ev[0] for ev in events] == expected_calls, "NVL probe order")
        cases.append(dict(kind=kind, start=hex(start), end_exclusive=hex(end), sha256=sha(code),
                          inputs=inputs, external_results=events, stop=hex(cpu.reg_read(UC_X86_REG_RIP)),
                          output=result))
    return dict(scope="New ELF interior branches only. Stop before construction, getmobo or non-AMD path.",
                amd_inputs=["check_if_amd", "GLOBAL_IS_STRIX_HALO"],
                nvl_inputs=["VZEDC substring matched", "valid_address(0x20)", "checkvrm"],
                output=["first constructor or boundary", "nvl_mb3 mode if applicable"], cases=cases)


def legacy_index(old, new):
    index = defaultdict(list)
    for path in sorted(REPORTS.glob("legacy-*-analysis.json")):
        report = read(path.stem)
        report = report.get("gui", report)
        if report.get("sha256") != OLD:
            continue
        for item in report.get("selected_functions", []):
            addr = item["address"]
            check(any((addr, item["size"], item["code_sha256"]) in old.names[n] for n in old.at[addr]),
                  path.name + ": " + hex(addr))
            index[addr].append(path.name)
    return [[sources, bridge(old, new, addr)] for addr, sources in sorted(index.items())]


def bridge(old, new, address):
    if address is None:
        return None
    names = sorted(old.at.get(address, []))
    return [hex(address), [[n, relation(old, new, n), [hex(a) for a, _, _ in new.names.get(n, [])]]
                           for n in names]]


def carryover(old, new):
    ledger = read("r7-coverage")
    items = ledger["semantic_items"]
    groups = items["groups"]
    pending = {k: [label, group, groups[group]["status"]] for k, (label, group) in items["items"].items()
               if groups[group]["status"] != "recovered"}
    functions = ledger["original_functions"]["entries"]
    mapped = {}
    for name, row in functions.items():
        addr = row["entry"].get("elf")
        mapped[name] = [row["status"], bridge(old, new, int(addr, 16) if addr else None)]
    callbacks = read("legacy-qt-callbacks-windows")
    check(callbacks["source_elf_sha256"] == OLD and not callbacks["metadata_mismatches"], "callback input")
    unscored = {}
    overlap = 0
    for cls in callbacks["classes"]:
        for m in cls["methods"]:
            name = cls["class"] + "::" + m["metadata_method"]
            check(m["metadata_target_match"] and m["outcome"] == "callback-boundary", name)
            if name in functions:
                check(mapped[name][1][0] == hex(m["target"]), name)
                overlap += 1
            else:
                unscored[name] = [m["method_index"], bridge(old, new, m["target"])]
    check((len(pending), len(mapped), overlap, len(unscored)) == (192, 144, 88, 363), "R7 scope changed")
    mailbox = read("legacy-mailbox-analysis")["gui"]
    check(mailbox["sha256"] == OLD, "mailbox input")
    return dict(source="r7-coverage.json", status_scope="R7 only. No R8 parity implied by a symbol or byte match.",
                semantic_totals=items["unique"], board_memberships=items["by_board"],
                pending_columns=["label", "r7_group", "r7_status"], pending=pending,
                pending_groups={k: v for k, v in groups.items() if v["status"] != "recovered"},
                bridge_format="[old VA, list of [symbol, raw relation by name, new VAs]]; null = no ELF anchor",
                function_columns=["r7_status", "bridge"], functions=mapped,
                callback_columns=["old method index", "bridge"], unscored_callbacks=unscored,
                mailbox_gui=[bridge(old, new, f["address"]) for f in mailbox["selected_functions"]],
                menu=ledger["main_menu"], granite=ledger["granite_common_words"])


def module(data, name):
    elf = elf64(data, "ET_REL")
    info = dict(v.decode().split("=", 1) for v in elf.get_section_by_name(".modinfo").data().split(b"\0")
                if b"=" in v)
    sections = list(elf.iter_sections())
    fops = read("legacy-fops-capabilities")["modules"][name]
    mailbox = read("legacy-mailbox-analysis")["modules"][name]
    check(sha(data) == fops["sha256"] == mailbox["sha256"], name)
    functions = {}
    for sym in elf.get_section_by_name(".symtab").iter_symbols():
        key = sym.name
        if (not isinstance(sym["st_shndx"], int) or sym["st_info"]["type"] != "STT_FUNC"
                or key.startswith("__pfx_") or key in ("init_module", "cleanup_module")):
            continue
        sec = sections[sym["st_shndx"]]
        off, size = sym["st_value"], sym["st_size"]
        check(size and off + size <= sec["sh_size"] and key not in functions, key)
        pos = sec["sh_offset"] + off
        functions[key] = [sec.name, hex(off), size, sha(data[pos:pos + size]), []]
    # Relocations within the body, grouped by named reference. Data references are not calls.
    for sec in sections:
        if sec["sh_type"] != "SHT_RELA":
            continue
        owner = sections[sec["sh_info"]]
        if not owner["sh_flags"] & 4:
            continue
        symtab = sections[sec["sh_link"]]
        for reloc in sec.iter_relocations():
            ref = symtab.get_symbol(reloc["r_info_sym"]).name
            if not ref:
                continue
            for section, addr, size, _, refs in functions.values():
                if section == owner.name and int(addr, 16) <= reloc["r_offset"] < int(addr, 16) + size:
                    if ref not in refs:
                        refs.append(ref)
    for f in mailbox["functions"]:
        check(functions[f["symbol"]][:4] == [f["section"], hex(f["offset"]), f["size"], f["code_sha256"]],
              name + "/" + f["symbol"])
    cu_names = sorted(cu.get_top_DIE().attributes["DW_AT_name"].value.decode().split("/")[-1]
                      for cu in elf.get_dwarf_info().iter_CUs())
    return dict(sha256=sha(data), vermagic=info["vermagic"].strip(), srcversion=info["srcversion"],
                dwarf_units=cu_names, fops_from_pinned_report=fops["fields"],
                functions=dict(sorted(functions.items())),
                mailbox_evidence=sorted(f["symbol"] for f in mailbox["functions"]))


def drivers(files):
    modules = {n: module(files[n], n) for n in MODULES}
    names = set(modules[MODULES[0]]["functions"])
    check(all(set(v["functions"]) == names for v in modules.values()), "driver symbols diverged")
    same = sorted(n for n in names if len({m["functions"][n][3] for m in modules.values()}) == 1)
    return dict(scope="ET_REL before relocation, excluding __pfx_ and init_module/cleanup_module aliases",
                function_columns=["section", "section_offset", "bytes", "raw_sha256", "named_relocation_refs"],
                common_names=len(names), same_raw_all_three=same, modules=modules)


def package(files, old_hashes, needed):
    digests = {k: sha(v) for k, v in files.items()}
    same = sorted(k for k, v in digests.items() if old_hashes.get(k) == v)
    libs = {k[6:]: v for k, v in files.items() if k.startswith("mylib/")}
    links = {k: v[8:].decode("utf-16-le") for k, v in libs.items() if v.startswith(b"IntxLNK\x01")}
    shared = sorted(k for k, v in libs.items() if v.startswith(b"\x7fELF"))
    policy = "com.octool.qt.policy"
    action = ET.fromstring(files[policy]).find("action")
    check(len(libs) == len(links) + len(shared) and all(v in shared for v in links.values()), "library format")
    check(all("mylib/" + k in same for k in libs) and policy in same, "reuse inputs changed")
    return dict(old_files=len(old_hashes), new_files=len(files), same_count=len(same),
                changed=sorted((digests.keys() & old_hashes.keys()) - set(same)),
                old_only=sorted(old_hashes.keys() - digests.keys()), new_only=sorted(digests.keys() - old_hashes.keys()),
                new_sha256=digests, old_sha256_if_different={k: v for k, v in old_hashes.items() if k not in same},
                libraries=dict(same_files=len(libs), elf_files=len(shared), link_records=links,
                               needed_names_absent_from_mylib=sorted(set(needed) - libs.keys())),
                policy=dict(action=action.attrib["id"], annotations={n.attrib["key"]: n.text
                                                                  for n in action.findall("annotate")}))


def inventory(directory, symbols):
    check(sha(ARCHIVE.read_bytes()) == ARCHIVE_SHA, "wrong baseline zip")
    with ZipFile(ARCHIVE) as z:
        old_data = z.read("octool-linux/octool")
        hashes = {k[len("octool-linux/"):]: sha(z.read(k)) for k in sorted(z.namelist())
                  if k.startswith("octool-linux/") and not k.endswith("/")}
    files = {f.relative_to(directory).as_posix(): f.read_bytes()
             for f in sorted(directory.rglob("*")) if f.is_file()}
    check(sha(old_data) == OLD and sha(files["octool"]) == NEW, "unexpected GUI image")
    old, new = Program(old_data), Program(files["octool"])
    rea = read("r8-rea-comparison")["comparisons"]
    for name in ["octool"] + MODULES:
        state = "unchanged" if hashes[name] == sha(files[name]) else "changed"
        check(rea[name]["normalized_result"]["status"] == state, "REA disagrees: " + name)
    setup = setup_delta(old, new)
    return dict(schema=1, archive_sha256=ARCHIVE_SHA, rea="r8-rea-comparison.json",
                package=package(files, hashes, new.needed), program=program_delta(old, new, symbols),
                qt=qt_delta(old, new), setup=setup, routes=routes(old, new, setup),
                board_probes=board_probes(new), r7=carryover(old, new),
                legacy_source_bridges=legacy_index(old, new), drivers=drivers(files))


def render(value, depth=0):
    # One line per class, callback, symbol or driver function. Avoid machine-local paths and timestamps.
    if isinstance(value, dict) and value:
        indent = "  " * depth
        return "{\n" + ",\n".join(indent + "  " + json.dumps(k, ensure_ascii=False) + ": " + render(v, depth + 1)
                                  for k, v in value.items()) + "\n" + indent + "}"
    if isinstance(value, list) and len(value) > 25 and isinstance(value[0], list):
        indent = "  " * depth
        return "[\n" + ",\n".join(indent + "  " + render(v, depth + 1) for v in value) + "\n" + indent + "]"
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))


def markdown(data):
    setup = data["setup"]["new"]
    routes = data["routes"]["actions"]
    prior = data["r7"]
    statuses = {"inventory_only_unassessed": "待评估", "partial_or_related_function": "部分或关联",
                "untouched_feature_body": "本体未还原"}
    out = ["# R8 Linux 逐项盘点", "",
           "由 [盘点脚本](../../analysis/tools/inventory-r8-linux.py) 生成。"
           "参见[还原计划](../r8-recovery-plan.md)和[机器清单](r8-linux-inventory.json)。", "",
           "## 主窗口初始动作", "",
           "按新版 Linux 菜单顺序排列，最后列出未挂接项。状态引用 R7 双版本功能台账。"
           "地址为原 ELF 虚拟地址。形态差异按屏蔽相对寻址后的指令字节判断，"
           "目标差异按直接外部边的已定义符号列表判断。未检出差异仍需复验下游逻辑。"
           "构造列只摘录直接调用且有 Qt 元数据的类，去重并排除 Q 前缀。", ""]
    groups = [(row["title"], row["actions"]) for row in setup["menus"].values()]
    groups.append(("未挂接", [k for k, row in setup["actions"].items() if not row["owners"]]))
    for title, keys in groups:
        out.extend(["### " + title, "", "| 动作 | 标题 | 旧槽 → 新槽 | 差异 | 新版直接构造线索 | R7 |",
                    "|---|---|---|---|---|---|"])
        for key in keys:
            route = routes[key]
            site, delta, ctors = "—", "未找到同名槽", []
            if route:
                _, left, right = route
                site = f"`{left[0]}` → `{right[0]}`"
                diff = []
                if left[2] != right[2]:
                    diff.append("形态")
                if [x[2] for x in left[3]] != [x[2] for x in right[3]]:
                    diff.append("目标序列")
                delta = "、".join(diff) or "未检出"
                for _, _, names in right[3]:
                    for name in names:
                        match = re.match(r"_ZN[0-9]+(\w+)C[12]E", name)
                        if match and match[1] in data["qt"]["new_classes"] and not match[1].startswith("Q"):
                            if match[1] not in ctors:
                                ctors.append(match[1])
            state = prior["menu"]["feature_body_assessment"].get(key)
            label = setup["actions"][key]["text"].replace("|", "&#124;")
            out.append(f"| `{key}` | {label} | {site} | {delta} | {', '.join(ctors) or '—'} | "
                       f"{statuses[state[0]] if state else '未挂接'} |")
        out.append("")
    out.extend(["## R7 未闭环结果", "", "每个 ID 仅出现一次。共享项列明两个平台。"
                "各组原始范围和证据路径见机器清单的 `r7.pending_groups`。", "",
                "| 平台 | 分组 | ID | 结果 | 状态 |", "|---|---|---|---|---|"])
    states = {"partial": "部分", "hardware_only": "仅缺真机", "untouched": "本体未还原"}
    for key, (label, group, status) in sorted(prior["pending"].items(), key=lambda x: (x[1][1], x[0])):
        boards = ", ".join(prior["pending_groups"][group]["boards"])
        label = label.replace("|", "&#124;")
        out.append(f"| {boards} | `{group}` | `{key}` | {label} | {states[status]} |")
    out.extend(["", "## 三份模块的同名函数", "",
                "列中为节名、节内偏移和字节数。邮箱列表示曾进入旧版邮箱静态报告，"
                "空白不说明其他研究是否覆盖。原始哈希在应用重定位前计算。", "",
                "| 函数 | 6.2 | 6.8 | 6.17 | 邮箱 | 三版原始哈希一致 |", "|---|---|---|---|---|---|"])
    drivers = data["drivers"]
    for key in drivers["modules"][MODULES[0]]["functions"]:
        values = []
        for mod in MODULES:
            record = drivers["modules"][mod]
            section, off, size = record["functions"][key][:3]
            values.append(f"{section}+{off} ({size})")
        prior_mailbox = all(key in rec["mailbox_evidence"] for rec in drivers["modules"].values())
        out.append(f"| `{key}` | {' | '.join(values)} | {'是' if prior_mailbox else ''} | "
                   f"{'是' if key in drivers['same_raw_all_three'] else '否'} |")
    return "\n".join(out) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path, default=ROOT / "octool-linux")
    parser.add_argument("--output", type=Path, default=REPORTS / "r8-linux-inventory.json")
    parser.add_argument("--ledger", type=Path, default=REPORTS / "r8-linux-gaps.md")
    parser.add_argument("--symbols", type=Path, help="optional local JSONL of all defined function names and hashes")
    parser.add_argument("--check", action="store_true", help="compare with --output without replacing it")
    args = parser.parse_args()
    result = inventory(args.directory, args.symbols)
    outputs = [(args.output, render(result) + "\n"), (args.ledger, markdown(result))]
    for path, value in outputs:
        data = value.encode("utf-8")
        if args.check:
            check(path.read_bytes().replace(b"\r\n", b"\n") == data, path.name + " mismatch")
        else:
            path.write_bytes(data)
        print(path.name, len(data), sha(data))


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""R10 Track 4 Worker 1: Deep static + Unicorn REA for original .ko module #0.

Inspects the alphabetically first *.ko in --kmod-dir (for octool-linux:
peter_kernel.ko) using pyelftools + capstone + unicorn, or runs a CI-safe
self-test (--selftest) on an in-memory synthetic ET_REL x86_64 module with
ZERO raw binary slices from proprietary modules.

Strictly read-only on octool-linux/, port/, gui/, and cli/.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import re
import struct
import sys
from collections import Counter
from pathlib import Path
from typing import Any

from capstone import CS_ARCH_X86, CS_MODE_64, Cs
from elftools.elf.elffile import ELFFile
from elftools.elf.relocation import RelocationSection
from unicorn import (
    UC_ARCH_X86,
    UC_HOOK_CODE,
    UC_HOOK_INSN,
    UC_HOOK_MEM_READ,
    UC_HOOK_MEM_WRITE,
    UC_MODE_64,
    Uc,
    UcError,
)
from unicorn.x86_const import (
    UC_X86_INS_IN,
    UC_X86_INS_OUT,
    UC_X86_REG_EAX,
    UC_X86_REG_RAX,
    UC_X86_REG_RBP,
    UC_X86_REG_RBX,
    UC_X86_REG_RCX,
    UC_X86_REG_RDI,
    UC_X86_REG_RDX,
    UC_X86_REG_RIP,
    UC_X86_REG_RSI,
    UC_X86_REG_RSP,
)

REPO_ROOT_DEFAULT = Path(__file__).resolve().parents[2]

# Relocatable x86_64 ELF constants
R_X86_64_64 = 1
R_X86_64_PC32 = 2
R_X86_64_PLT32 = 4
R_X86_64_32 = 10
R_X86_64_32S = 11

# Unicorn memory layout (all inside low 31-bit addresses so R_X86_64_32S and
# R_X86_64_PC32/PLT32 fit cleanly without sign-extension overflow).
EMU_IMG_BASE = 0x10000000
EMU_STUB_BASE = 0x14000000
EMU_STUB_STRIDE = 0x20
EMU_RET_TRAMP = 0x15000000
EMU_STACK_BASE = 0x16000000
EMU_STACK_SIZE = 0x20000
EMU_MBOX_BASE = 0x17000000
EMU_REQ_BASE = 0x17010000
EMU_MMIO_BASE = 0x18000000
EMU_MMIO_SIZE = 0x20000
EMU_UBUF_BASE = 0x19000000
EMU_FILE_BASE = 0x19010000
EMU_INFO_BASE = 0x19011000
EMU_OFF_BASE = 0x19012000

KERNEL_API_CATEGORIES = {
    "locking_sync": (
        "_raw_spin_lock",
        "_raw_spin_unlock",
        "spin_lock",
        "mutex_lock",
        "mutex_unlock",
        "__mutex_init",
        "down_",
        "up_",
        "rcu_read_lock",
    ),
    "delay_sleep": (
        "__udelay",
        "__ndelay",
        "__const_udelay",
        "msleep",
        "usleep_range",
        "schedule",
        "cond_resched",
    ),
    "smbus_i2c": (
        "i2c_",
        "smbus_",
    ),
    "acpi_ec": (
        "ec_read",
        "ec_write",
        "acpi_",
    ),
    "pci_core": (
        "pci_get_",
        "pci_read_config",
        "pci_write_config",
        "pci_cfg_access",
        "raw_pci_",
    ),
    "msr_safe": (
        "rdmsr_safe",
        "wrmsr_safe",
        "smp_call_function",
    ),
}

LOCK_MNEMONICS = {"xchg", "cmpxchg"}
BARRIER_MNEMONICS = {"mfence", "sfence", "lfence"}
IRQ_MNEMONICS = {"cli", "sti"}
COND_BRANCH_MNEMONICS = {
    "ja", "jae", "jb", "jbe", "je", "jg", "jge", "jl", "jle",
    "jne", "jno", "jnp", "jns", "jo", "jp", "js", "jrcxz", "loop",
}


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def decode_cstr(buf: bytes, offset: int, limit: int = 128) -> str | None:
    if offset < 0 or offset >= len(buf):
        return None
    end = buf.find(b"\x00", offset)
    if end == -1:
        end = min(len(buf), offset + limit)
    return buf[offset:end].decode("utf-8", errors="replace")


def parse_modinfo(elf: ELFFile) -> dict[str, list[str]]:
    sec = elf.get_section_by_name(".modinfo")
    info: dict[str, list[str]] = {}
    if not sec:
        return info
    for raw in sec.data().split(b"\x00"):
        if not raw:
            continue
        text = raw.decode("utf-8", errors="replace")
        if "=" in text:
            k, v = text.split("=", 1)
            info.setdefault(k, []).append(v)
    return info


def parse_versions(elf: ELFFile) -> list[dict[str, Any]]:
    sec = elf.get_section_by_name("__versions")
    if not sec:
        return []
    raw = sec.data()
    out = []
    for off in range(0, len(raw), 64):
        chunk = raw[off:off + 64]
        if len(chunk) < 64:
            break
        crc = struct.unpack_from("<Q", chunk, 0)[0]
        name = chunk[8:].split(b"\x00", 1)[0].decode("utf-8", errors="replace")
        if name:
            out.append({"symbol": name, "crc": f"0x{crc:08x}"})
    return out


def build_reloc_map(elf: ELFFile) -> dict[int, dict[int, dict[str, Any]]]:
    relocs: dict[int, dict[int, dict[str, Any]]] = {}
    for sec in elf.iter_sections():
        if not isinstance(sec, RelocationSection):
            continue
        target_idx = sec["sh_info"]
        symtab = elf.get_section(sec["sh_link"])
        mp = relocs.setdefault(target_idx, {})
        for rel in sec.iter_relocations():
            sym = symtab.get_symbol(rel["r_info_sym"])
            shndx = sym["st_shndx"]
            sname = sym.name
            sec_ref = None
            if isinstance(shndx, int):
                sec_ref = elf.get_section(shndx).name
                if not sname:
                    sname = sec_ref
            mp[rel["r_offset"]] = {
                "symbol": sname,
                "sym_shndx": shndx,
                "sym_section": sec_ref,
                "sym_value": sym["st_value"],
                "addend": rel["r_addend"] if rel.is_RELA() else 0,
                "type": rel["r_info_type"],
            }
    return relocs


def resolve_dwarf_info(elf: ELFFile) -> dict[str, Any]:
    result: dict[str, Any] = {
        "has_dwarf": False,
        "cus": [],
        "subprograms": {},
        "inlined_in_parse": {},
        "structs": {},
    }
    if not elf.has_dwarf_info():
        return result
    result["has_dwarf"] = True
    di = elf.get_dwarf_info()
    wanted_structs = {
        "_MY_REQUEST",
        "mmap_info",
        "file",
        "file_operations",
        "vm_area_struct",
        "vm_fault",
        "cpuinfo_x86",
        "cpuinfo_topology",
    }

    def die_name_and_line(cu: Any, die: Any) -> tuple[str | None, int | None]:
        name_attr = die.attributes.get("DW_AT_name")
        line_attr = die.attributes.get("DW_AT_decl_line")
        name = name_attr.value.decode("utf-8", errors="replace") if name_attr else None
        line = int(line_attr.value) if line_attr else None
        if (name is None or line is None) and "DW_AT_abstract_origin" in die.attributes:
            ao = die.attributes["DW_AT_abstract_origin"]
            ref_off = ao.value if ao.form == "DW_FORM_ref_addr" else cu.cu_offset + ao.value
            try:
                ref = cu.get_DIE_from_refaddr(ref_off)
                rname, rline = die_name_and_line(cu, ref)
                name = name or rname
                line = line if line is not None else rline
            except Exception:
                pass
        return name, line

    for cu in di.iter_CUs():
        top = cu.get_top_DIE()
        cu_name = top.attributes.get("DW_AT_name")
        cu_dir = top.attributes.get("DW_AT_comp_dir")
        cu_prod = top.attributes.get("DW_AT_producer")
        result["cus"].append({
            "name": cu_name.value.decode("utf-8", errors="replace") if cu_name else None,
            "comp_dir": cu_dir.value.decode("utf-8", errors="replace") if cu_dir else None,
            "producer": cu_prod.value.decode("utf-8", errors="replace") if cu_prod else None,
        })
        for die in cu.iter_DIEs():
            if die.tag == "DW_TAG_subprogram" and "DW_AT_low_pc" in die.attributes:
                nm, ln = die_name_and_line(cu, die)
                if nm:
                    result["subprograms"][nm] = {
                        "decl_line": ln,
                        "low_pc": int(die.attributes["DW_AT_low_pc"].value),
                    }
                    if nm == "parse_user_request":
                        inlined: list[str] = []
                        stack = list(die.iter_children())
                        while stack:
                            ch = stack.pop()
                            if ch.tag == "DW_TAG_inlined_subroutine":
                                inm, _ = die_name_and_line(cu, ch)
                                if inm:
                                    inlined.append(inm)
                            stack.extend(ch.iter_children())
                        result["inlined_in_parse"] = dict(Counter(inlined))
            elif die.tag == "DW_TAG_structure_type":
                nm_attr = die.attributes.get("DW_AT_name")
                sz_attr = die.attributes.get("DW_AT_byte_size")
                if nm_attr and sz_attr:
                    snm = nm_attr.value.decode("utf-8", errors="replace")
                    if snm in wanted_structs and snm not in result["structs"]:
                        members: dict[str, int] = {}
                        for ch in die.iter_children():
                            if (
                                ch.tag == "DW_TAG_member"
                                and "DW_AT_name" in ch.attributes
                                and "DW_AT_data_member_location" in ch.attributes
                            ):
                                mname = ch.attributes["DW_AT_name"].value.decode(
                                    "utf-8", errors="replace"
                                )
                                mloc = ch.attributes["DW_AT_data_member_location"].value
                                if isinstance(mloc, int):
                                    members[mname] = mloc
                        result["structs"][snm] = {
                            "byte_size": int(sz_attr.value),
                            "members": members,
                        }
    return result


def inspect_fops_and_vmops(
    elf: ELFFile,
    relocs: dict[int, dict[int, dict[str, Any]]],
    dwarf: dict[str, Any],
) -> dict[str, Any]:
    symtab = elf.get_section_by_name(".symtab")
    sec_list = list(elf.iter_sections())
    out: dict[str, Any] = {
        "fops": None,
        "vm_ops": None,
        "ioctl_numbers": [],
    }

    def sym_at_sec_off(sec_name: str, off: int) -> str:
        for s in symtab.iter_symbols():
            if (
                s["st_info"]["type"] == "STT_FUNC"
                and not s.name.startswith("__pfx_")
                and isinstance(s["st_shndx"], int)
                and elf.get_section(s["st_shndx"]).name == sec_name
                and s["st_value"] == off
            ):
                return s.name
        return f"{sec_name}+0x{off:x}"

    for obj_name in ("fops", "vm_ops"):
        matches = [
            s for s in symtab.iter_symbols()
            if s.name == obj_name and s["st_info"]["type"] == "STT_OBJECT"
        ]
        if not matches:
            continue
        obj = matches[0]
        shndx = obj["st_shndx"]
        sec = elf.get_section(shndx)
        start, size = obj["st_value"], obj["st_size"]
        raw = sec.data()[start:start + size]
        sec_rels = relocs.get(shndx, {})
        populated: dict[int, str] = {}
        for r_off, r_info in sorted(sec_rels.items()):
            if start <= r_off < start + size:
                rel_off = r_off - start
                if r_info["symbol"] in (".text", ".init.text", ".exit.text"):
                    target = sym_at_sec_off(r_info["symbol"], r_info["addend"])
                else:
                    target = r_info["symbol"]
                populated[rel_off] = target

        entry: dict[str, Any] = {
            "section": sec.name,
            "offset": start,
            "size": size,
            "populated_offsets": {f"0x{k:x}": v for k, v in populated.items()},
        }
        if obj_name == "fops":
            fops_members = dwarf.get("structs", {}).get("file_operations", {}).get("members", {})
            if not fops_members:
                # Fallback offsets for synthetic selftest without DWARF
                fops_members = {
                    "owner": 0,
                    "llseek": 8,
                    "read": 16,
                    "write": 24,
                    "unlocked_ioctl": 72,
                    "compat_ioctl": 80,
                    "mmap": 88,
                    "open": 104,
                    "release": 120,
                }
            checked: dict[str, Any] = {}
            for m in ("owner", "llseek", "read", "write", "unlocked_ioctl", "compat_ioctl", "mmap", "open", "release"):
                if m in fops_members and fops_members[m] + 8 <= size:
                    moff = fops_members[m]
                    is_zero = raw[moff:moff + 8] == b"\x00" * 8 and moff not in populated
                    checked[m] = {
                        "offset": moff,
                        "target": populated.get(moff),
                        "is_null": is_zero,
                    }
            entry["fields"] = checked
            entry["unlocked_ioctl_null"] = bool(checked.get("unlocked_ioctl", {}).get("is_null"))
            entry["compat_ioctl_null"] = bool(checked.get("compat_ioctl", {}).get("is_null"))
        out[obj_name] = entry

    # Also confirm __ksymtab* exported symbols
    ksymtab_secs = [s.name for s in sec_list if s.name.startswith("__ksymtab")]
    out["ksymtab_sections"] = ksymtab_secs
    out["exported_kernel_symbol_count"] = 0 if not ksymtab_secs else sum(
        elf.get_section_by_name(n)["sh_size"] for n in ksymtab_secs
    )
    return out


def analyze_functions_static(
    elf: ELFFile,
    relocs: dict[int, dict[int, dict[str, Any]]],
    dwarf: dict[str, Any],
) -> dict[str, Any]:
    symtab = elf.get_section_by_name(".symtab")
    cs = Cs(CS_ARCH_X86, CS_MODE_64)

    by_loc: dict[tuple[int, int], dict[str, Any]] = {}
    prefix_syms: list[str] = []
    for sym in symtab.iter_symbols():
        if sym["st_info"]["type"] != "STT_FUNC":
            continue
        shndx = sym["st_shndx"]
        if not isinstance(shndx, int):
            continue
        if sym.name.startswith("__pfx_"):
            prefix_syms.append(sym.name)
            continue
        key = (shndx, sym["st_value"])
        if key not in by_loc:
            by_loc[key] = {
                "shndx": shndx,
                "section": elf.get_section(shndx).name,
                "offset": sym["st_value"],
                "size": sym["st_size"],
                "names": [sym.name],
                "binds": {sym.name: sym["st_info"]["bind"]},
            }
        else:
            by_loc[key]["names"].append(sym.name)
            by_loc[key]["binds"][sym.name] = sym["st_info"]["bind"]

    def canonical_name(names: list[str]) -> str:
        # Prefer descriptive name over init_module / cleanup_module alias
        for n in names:
            if n not in ("init_module", "cleanup_module"):
                return n
        return names[0]

    def resolve_str(sec_name: str, off: int) -> str | None:
        if not sec_name or not sec_name.startswith(".rodata.str"):
            return None
        s = elf.get_section_by_name(sec_name)
        return decode_cstr(s.data(), off) if s else None

    functions: list[dict[str, Any]] = []
    agg_hw_counts: Counter[str] = Counter()
    all_loops: list[dict[str, Any]] = []
    all_errors: list[dict[str, Any]] = []

    for (_, _), meta in sorted(by_loc.items(), key=lambda kv: (kv[1]["section"], kv[1]["offset"])):
        name = canonical_name(meta["names"])
        aliases = [n for n in meta["names"] if n != name]
        sec = elf.get_section(meta["shndx"])
        start = meta["offset"]
        size = meta["size"]
        code = sec.data()[start:start + size]
        sec_rels = relocs.get(meta["shndx"], {})

        insns = list(cs.disasm(code, start))
        calls: list[str] = []
        strings: list[str] = []
        hw_ops: Counter[str] = Counter()
        immediates: set[int] = set()
        loops: list[dict[str, Any]] = []
        ret_consts: list[int] = []
        err_checks: list[str] = []
        mbox_writes: list[dict[str, Any]] = []
        mmio_probes: list[int] = []
        pci_anomalies: list[str] = []
        ec_anomalies: list[str] = []
        lock_insns: list[str] = []
        barrier_insns: list[str] = []
        irq_insns: list[str] = []

        last_eax_imm: int | None = None
        last_edi_imm: int | None = None
        last_out_port_dx: int | None = None
        saw_in_between_out_and_8086 = False
        saw_out_cf8_probe = False

        for ins in insns:
            mn = ins.mnemonic
            op = ins.op_str
            # Gather relocations on this instruction
            ins_rels = []
            for roff in range(ins.address, ins.address + ins.size):
                if roff in sec_rels:
                    ins_rels.append(sec_rels[roff])
            for r in ins_rels:
                symn = r["symbol"]
                if mn == "call" and symn not in ("__fentry__",):
                    calls.append(symn)
                sval = resolve_str(symn, r["addend"])
                if sval is not None:
                    strings.append(sval)

            # Hardware instruction classification
            if mn in ("rdmsr", "wrmsr", "cpuid", "rdtsc", "in", "out", "ud2"):
                hw_ops[mn] += 1
                agg_hw_counts[mn] += 1
            if ins.mnemonic.startswith("lock ") or "lock " in f"{mn} {op}":
                lock_insns.append(f"+0x{ins.address:x}: {mn} {op}")
            if mn in BARRIER_MNEMONICS:
                barrier_insns.append(f"+0x{ins.address:x}: {mn} {op}")
            if mn in IRQ_MNEMONICS:
                irq_insns.append(f"+0x{ins.address:x}: {mn} {op}")

            # Immediate extraction
            for m in re.finditer(r"\b0x([0-9a-fA-F]+)\b", op):
                immediates.add(int(m.group(1), 16))

            # Track constant loads into edi (ioremap phys) & eax (return values)
            if mn in ("mov", "movabs"):
                parts = [p.strip() for p in op.split(",", 1)]
                if len(parts) == 2:
                    dst, src = parts
                    if dst in ("edi", "rdi") and re.fullmatch(r"0x[0-9a-fA-F]+|[0-9]+", src):
                        last_edi_imm = int(src, 0)
                    elif dst in ("eax", "rax", "ebx", "rbx") and re.fullmatch(
                        r"0x[0-9a-fA-F]+|-?0x[0-9a-fA-F]+|[0-9]+", src
                    ):
                        val = int(src, 0)
                        if dst in ("eax", "rax"):
                            last_eax_imm = val
                        if dst == "rbx" and val == 0xFFFFFFFFFFFFFFF2:
                            ret_consts.append(-14)
                    elif dst in ("rdx", "edx", "dx") and re.fullmatch(r"0x[0-9a-fA-F]+|[0-9]+", src):
                        last_out_port_dx = int(src, 0)
            elif mn == "xor" and op in ("eax, eax", "rax, rax"):
                last_eax_imm = 0

            if mn == "call" and any(r["symbol"] == "ioremap" for r in ins_rels):
                if last_edi_imm is not None and last_edi_imm >= 0xFE000000:
                    mmio_probes.append(last_edi_imm)
                last_edi_imm = None

            if mn == "jmp" and any(r["symbol"] == "__x86_return_thunk" for r in ins_rels):
                if last_eax_imm is not None:
                    signed_ret = last_eax_imm - (1 << 32) if last_eax_imm >= 0x80000000 else last_eax_imm
                    ret_consts.append(signed_ret)
            elif mn == "jmp" and last_eax_imm == 0xFFFFFFFF:
                ret_consts.append(-1)

            # Error checks
            if mn == "cmp":
                if "-0x1000" in op:
                    err_checks.append("IS_ERR (cmp -0x1000)")
                elif "-0xc" in op:
                    err_checks.append("ENOMEM_ONLY (cmp -0xc)")
                elif op.endswith(", -1"):
                    err_checks.append("MINUS_ONE_ONLY (cmp -1)")
                elif "0x8086" in op:
                    if saw_out_cf8_probe and not saw_in_between_out_and_8086:
                        pci_anomalies.append("missing_in_0xcfc_before_cmp_0x8086")

            # Track PCI CF8/CFC anomaly
            if mn == "out" and "eax" in op:
                saw_out_cf8_probe = True
                saw_in_between_out_and_8086 = False
            elif mn == "in" and "eax" in op:
                saw_in_between_out_and_8086 = True

            # Track mailbox writes [reg] = 1 vs [reg + 8] = ...
            if mn == "mov" and re.match(r"qword ptr \[(rax|rdx|r12)\], 1$", op):
                mbox_writes.append({"addr": ins.address, "slot": 0, "insn": f"{mn} {op}"})
            elif mn == "mov" and re.match(r"qword ptr \[(rax|rdx|r12) \+ 8\], ", op):
                mbox_writes.append({"addr": ins.address, "slot": 1, "insn": f"{mn} {op}"})

        # True CFG back-edge loop detection (excludes cold-tail jumps back to epilogue)
        addr_to_idx = {ins.address: idx for idx, ins in enumerate(insns)}
        succs: dict[int, list[int]] = {}
        for idx, ins in enumerate(insns):
            s_list: list[int] = []
            mn_i = ins.mnemonic
            ins_is_ret = mn_i in ("ret", "ud2") or (
                mn_i == "jmp"
                and any(
                    sec_rels.get(roff, {}).get("symbol") == "__x86_return_thunk"
                    for roff in range(ins.address, ins.address + ins.size)
                )
            )
            if not ins_is_ret:
                if mn_i == "jmp":
                    try:
                        tgt = int(ins.op_str, 0)
                        if tgt in addr_to_idx:
                            s_list.append(addr_to_idx[tgt])
                    except ValueError:
                        pass
                else:
                    if idx + 1 < len(insns):
                        s_list.append(idx + 1)
                    if mn_i in COND_BRANCH_MNEMONICS:
                        try:
                            tgt = int(ins.op_str, 0)
                            if tgt in addr_to_idx:
                                s_list.append(addr_to_idx[tgt])
                        except ValueError:
                            pass
            succs[idx] = s_list

        for idx, ins in enumerate(insns):
            if ins.mnemonic in COND_BRANCH_MNEMONICS:
                try:
                    target = int(ins.op_str, 0)
                except ValueError:
                    continue
                if start <= target < ins.address and target in addr_to_idx:
                    t_idx = addr_to_idx[target]
                    # Confirm cycle: target can reach this branch instruction
                    seen: set[int] = set()
                    stack = [t_idx]
                    reaches = False
                    while stack:
                        cur = stack.pop()
                        if cur == idx:
                            reaches = True
                            break
                        if cur in seen:
                            continue
                        seen.add(cur)
                        stack.extend(succs.get(cur, ()))
                    if reaches:
                        loops.append({
                            "function": name,
                            "loop_start": f"+0x{target:x}",
                            "branch_addr": f"+0x{ins.address:x}",
                            "mnemonic": ins.mnemonic,
                            "span_bytes": ins.address - target,
                        })

        # Detect mem_read32 store-order inversion (slot 0 before slot 1)
        slot0_addrs = [w["addr"] for w in mbox_writes if w["slot"] == 0]
        slot1_addrs = [w["addr"] for w in mbox_writes if w["slot"] == 1]
        done_before_result = bool(slot0_addrs and slot1_addrs and min(slot0_addrs) < min(slot1_addrs))

        # Detect mem_read64 split 2x readl
        split_readl = False
        if name == "mem_read64":
            dw_loads = [
                ins for ins in insns
                if ins.mnemonic == "mov" and "dword ptr [rbx" in ins.op_str
            ]
            split_readl = len(dw_loads) >= 2

        # Detect PCI decimal multipliers / off-by-one 0xe0000000 - 1
        if 0xF4240 in immediates and 0x7D00 in immediates and 0xFA0 in immediates:
            pci_anomalies.append("decimal_ecam_multipliers_1000000_32000_4000")
        if 0xE0000000 in immediates and any(
            ins.mnemonic == "dec" and ins.op_str == "esi" for ins in insns
        ):
            pci_anomalies.append("off_by_one_ecam_base_0xdfffffff")

        # Detect EC wait_ec_free / wait_obf eax-clobber infinite loop
        if 0x66 in immediates and 0x3E8 in immediates:
            has_xor_rax = any(ins.mnemonic == "xor" and ins.op_str == "rax, rax" for ins in insns)
            has_in_al = any(ins.mnemonic == "in" and ins.op_str == "al, dx" for ins in insns)
            has_sub_eax_1 = any(ins.mnemonic == "sub" and ins.op_str == "eax, 1" for ins in insns)
            if has_xor_rax and has_in_al and has_sub_eax_1:
                ec_anomalies.append("inline_asm_clobbers_eax_loop_counter_infinite_spin")

        all_loops.extend(loops)
        if ret_consts or err_checks:
            all_errors.append({
                "function": name,
                "return_constants": sorted(set(ret_consts)),
                "error_checks": sorted(set(err_checks)),
            })

        dwarf_fn = dwarf.get("subprograms", {}).get(name, {})
        functions.append({
            "name": name,
            "aliases": aliases,
            "section": meta["section"],
            "offset": start,
            "size": size,
            "bind": meta["binds"][name],
            "decl_line": dwarf_fn.get("decl_line"),
            "insn_count": len(insns),
            "calls": sorted(set(calls)),
            "strings": sorted(set(strings)),
            "hw_ops": dict(hw_ops),
            "lock_insns": lock_insns,
            "barrier_insns": barrier_insns,
            "irq_insns": irq_insns,
            "loops": loops,
            "return_constants": sorted(set(ret_consts)),
            "error_checks": sorted(set(err_checks)),
            "done_before_result": done_before_result,
            "split_readl_64": split_readl,
            "hardcoded_mmio_probes": [f"0x{a:x}" for a in mmio_probes],
            "pci_anomalies": pci_anomalies,
            "ec_anomalies": ec_anomalies,
            "msr_constants": [f"0x{x:x}" for x in sorted(immediates) if 0xC0000000 <= x <= 0xC00FFFFF],
        })

    # Inspect undefined kernel imports
    undef_imports = sorted({
        s.name for s in symtab.iter_symbols()
        if s["st_shndx"] == "SHN_UNDEF" and s.name
    })
    import_categories: dict[str, list[str]] = {}
    for cat, prefixes in KERNEL_API_CATEGORIES.items():
        import_categories[cat] = [
            imp for imp in undef_imports
            if any(imp.startswith(p) for p in prefixes)
        ]

    # Inspect special sections (.smp_locks, __ex_table, __bug_table, __jump_table)
    special_sections = {}
    for sname in (".smp_locks", "__ex_table", "__bug_table", "__jump_table"):
        s = elf.get_section_by_name(sname)
        special_sections[sname] = s["sh_size"] if s else 0

    return {
        "unique_function_count": len(functions),
        "prefix_symbol_count": len(prefix_syms),
        "functions": functions,
        "hw_insn_totals": dict(agg_hw_counts),
        "undef_imports": undef_imports,
        "import_categories": import_categories,
        "special_sections": special_sections,
        "all_loops": all_loops,
        "error_summary": all_errors,
    }


class RelocatedKoEmulator:
    """Loads an ET_REL x86_64 .ko into Unicorn with relocations & kernel stubs."""

    def __init__(self, ko_bytes: bytes) -> None:
        self.elf = ELFFile(io.BytesIO(ko_bytes))
        self.symtab = self.elf.get_section_by_name(".symtab")
        self.sec_addrs: dict[int, int] = {}
        self.sec_by_name: dict[str, int] = {}
        self.sym_addrs: dict[str, int] = {}
        self.stub_addrs: dict[str, int] = {}
        self.addr_to_stub: dict[int, str] = {}
        self.addr_to_func: dict[int, str] = {}
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)
        self._load_image()

    def _align_up(self, val: int, align: int = 0x1000) -> int:
        return (val + align - 1) & ~(align - 1)

    def _load_image(self) -> None:
        # 1. Assign addresses to all allocatable / referenced sections
        cur = EMU_IMG_BASE
        loaded_secs: list[tuple[int, Any, int, int]] = []
        for idx, sec in enumerate(self.elf.iter_sections()):
            if sec["sh_size"] == 0:
                continue
            if sec["sh_type"] in ("SHT_PROGBITS", "SHT_NOBITS") and (sec["sh_flags"] & 0x2):
                sz = self._align_up(max(sec["sh_size"], 0x1000))
                self.sec_addrs[idx] = cur
                self.sec_by_name[sec.name] = cur
                loaded_secs.append((idx, sec, cur, sz))
                cur += sz + 0x1000

        # Map all sections
        for _, sec, base, sz in loaded_secs:
            self.uc.mem_map(base, sz)
            if sec["sh_type"] == "SHT_PROGBITS":
                self.uc.mem_write(base, sec.data())
            else:
                self.uc.mem_write(base, b"\x00" * sz)

        # Map stub region, return trampoline, stack, mailbox, req, mmio, user/file scratch
        stub_count = 128
        stub_region_size = self._align_up(stub_count * EMU_STUB_STRIDE)
        self.uc.mem_map(EMU_STUB_BASE, stub_region_size)
        # Fill stubs with RET (0xC3) so any unhooked stub returns cleanly
        self.uc.mem_write(EMU_STUB_BASE, b"\xc3" * stub_region_size)

        self.uc.mem_map(EMU_RET_TRAMP, 0x1000)
        self.uc.mem_write(EMU_RET_TRAMP, b"\x90\x90\x90\x90")

        self.uc.mem_map(EMU_STACK_BASE, EMU_STACK_SIZE)
        self.uc.mem_map(EMU_MBOX_BASE, 0x4000)
        self.uc.mem_map(EMU_REQ_BASE, 0x2000)
        self.uc.mem_map(EMU_MMIO_BASE, EMU_MMIO_SIZE)
        self.uc.mem_map(EMU_UBUF_BASE, 0x4000)
        self.uc.mem_map(EMU_FILE_BASE, 0x4000)

        # 2. Populate symbol addresses
        next_stub = EMU_STUB_BASE
        for sym in self.symtab.iter_symbols():
            shndx = sym["st_shndx"]
            name = sym.name
            if shndx == "SHN_UNDEF" and name:
                if name not in self.stub_addrs:
                    self.stub_addrs[name] = next_stub
                    self.addr_to_stub[next_stub] = name
                    self.sym_addrs[name] = next_stub
                    next_stub += EMU_STUB_STRIDE
            elif isinstance(shndx, int) and shndx in self.sec_addrs:
                addr = self.sec_addrs[shndx] + sym["st_value"]
                if name:
                    self.sym_addrs[name] = addr
                    if sym["st_info"]["type"] == "STT_FUNC" and not name.startswith("__pfx_"):
                        self.addr_to_func[addr] = name

        # 3. Apply relocations for executable/data sections
        for sec in self.elf.iter_sections():
            if not isinstance(sec, RelocationSection):
                continue
            target_idx = sec["sh_info"]
            if target_idx not in self.sec_addrs:
                continue
            target_base = self.sec_addrs[target_idx]
            symtab = self.elf.get_section(sec["sh_link"])
            for rel in sec.iter_relocations():
                sym = symtab.get_symbol(rel["r_info_sym"])
                shndx = sym["st_shndx"]
                if shndx == "SHN_UNDEF":
                    s_addr = self.stub_addrs.get(sym.name, EMU_STUB_BASE)
                elif isinstance(shndx, int) and shndx in self.sec_addrs:
                    s_addr = self.sec_addrs[shndx] + sym["st_value"]
                else:
                    continue
                addend = rel["r_addend"] if rel.is_RELA() else 0
                place = target_base + rel["r_offset"]
                rtype = rel["r_info_type"]
                if rtype == R_X86_64_64:
                    val = (s_addr + addend) & 0xFFFFFFFFFFFFFFFF
                    self.uc.mem_write(place, struct.pack("<Q", val))
                elif rtype in (R_X86_64_PC32, R_X86_64_PLT32):
                    val = (s_addr + addend - place) & 0xFFFFFFFF
                    self.uc.mem_write(place, struct.pack("<I", val))
                elif rtype in (R_X86_64_32, R_X86_64_32S):
                    val = (s_addr + addend) & 0xFFFFFFFF
                    self.uc.mem_write(place, struct.pack("<I", val))

    def read_cstr(self, addr: int, limit: int = 128) -> str:
        if addr == 0:
            return ""
        raw = bytes(self.uc.mem_read(addr, limit))
        end = raw.find(b"\x00")
        if end != -1:
            raw = raw[:end]
        return raw.decode("utf-8", errors="replace")

    def reset_runtime(self, user_id: int = 0) -> None:
        self.uc.mem_write(EMU_MBOX_BASE, b"\x00" * 0x1000)
        self.uc.mem_write(EMU_REQ_BASE, b"\x00" * 96)
        self.uc.mem_write(EMU_MMIO_BASE, b"\x00" * 0x2000)
        if "user_request" in self.sym_addrs:
            self.uc.mem_write(
                self.sym_addrs["user_request"] + user_id * 8,
                struct.pack("<Q", EMU_REQ_BASE),
            )
        if "p_data_addr" in self.sym_addrs:
            self.uc.mem_write(
                self.sym_addrs["p_data_addr"] + user_id * 8,
                struct.pack("<Q", EMU_MBOX_BASE),
            )
        if "num_users" in self.sym_addrs:
            self.uc.mem_write(self.sym_addrs["num_users"], struct.pack("<I", 0))

    def write_req(
        self,
        cmd: int = 0,
        user_id: int = 0,
        data: tuple[int, ...] = (),
    ) -> None:
        words = [cmd, user_id] + list(data) + [0] * (10 - len(data))
        self.uc.mem_write(EMU_REQ_BASE, struct.pack("<12Q", *words[:12]))

    def read_mbox(self, count: int = 5) -> list[int]:
        raw = bytes(self.uc.mem_read(EMU_MBOX_BASE, count * 8))
        return list(struct.unpack(f"<{count}Q", raw))

    def call_func(
        self,
        func_name: str,
        args: tuple[int, ...] = (),
        *,
        max_insns: int = 2000,
        init_rcx: int | None = None,
        stub_handlers: dict[str, Any] | None = None,
        port_in_cb: Any = None,
        port_out_cb: Any = None,
        priv_insn_cb: Any = None,
        mem_read_range: tuple[int, int, Any] | None = None,
        mem_write_range: tuple[int, int, Any] | None = None,
    ) -> dict[str, Any]:
        addr = self.sym_addrs[func_name]
        rsp = EMU_STACK_BASE + EMU_STACK_SIZE - 0x100
        self.uc.mem_write(rsp, struct.pack("<Q", EMU_RET_TRAMP))
        self.uc.reg_write(UC_X86_REG_RSP, rsp)
        self.uc.reg_write(UC_X86_REG_RBP, 0)
        self.uc.reg_write(UC_X86_REG_RAX, 0)
        self.uc.reg_write(UC_X86_REG_RBX, 0)
        self.uc.reg_write(UC_X86_REG_RCX, init_rcx if init_rcx is not None else 0)
        self.uc.reg_write(UC_X86_REG_RDX, 0)
        self.uc.reg_write(UC_X86_REG_RSI, 0)
        self.uc.reg_write(UC_X86_REG_RDI, 0)

        arg_regs = [UC_X86_REG_RDI, UC_X86_REG_RSI, UC_X86_REG_RDX, UC_X86_REG_RCX]
        for reg, val in zip(arg_regs, args):
            self.uc.reg_write(reg, val & 0xFFFFFFFFFFFFFFFF)

        hooks: list[int] = []
        state = {"steps": 0, "hit_limit": False, "error": None, "ubsan": 0}
        stub_handlers = stub_handlers or {}

        def on_code(uc: Uc, address: int, size: int, _ud: Any) -> None:
            state["steps"] += 1
            if state["steps"] > max_insns:
                state["hit_limit"] = True
                uc.emu_stop()
                return
            if address in self.addr_to_stub:
                sname = self.addr_to_stub[address]
                if sname == "__ubsan_handle_out_of_bounds":
                    state["ubsan"] += 1
                if sname in stub_handlers:
                    stub_handlers[sname](uc, self)
                return
            if size == 2 and priv_insn_cb is not None:
                op = bytes(uc.mem_read(address, 2))
                if op in (b"\x0f\x32", b"\x0f\x30", b"\x0f\xa2", b"\x0f\x31"):
                    priv_insn_cb(uc, op, address)
                    uc.reg_write(UC_X86_REG_RIP, address + 2)

        hooks.append(self.uc.hook_add(UC_HOOK_CODE, on_code))

        if port_in_cb is not None:
            def on_in(uc: Uc, port: int, size: int, _ud: Any) -> int:
                return int(port_in_cb(uc, port, size))
            hooks.append(self.uc.hook_add(UC_HOOK_INSN, on_in, None, 1, 0, UC_X86_INS_IN))

        if port_out_cb is not None:
            def on_out(uc: Uc, port: int, size: int, value: int, _ud: Any) -> None:
                port_out_cb(uc, port, size, value)
            hooks.append(self.uc.hook_add(UC_HOOK_INSN, on_out, None, 1, 0, UC_X86_INS_OUT))

        if mem_read_range is not None:
            r_start, r_end, r_cb = mem_read_range
            hooks.append(self.uc.hook_add(UC_HOOK_MEM_READ, r_cb, None, r_start, r_end))

        if mem_write_range is not None:
            w_start, w_end, w_cb = mem_write_range
            hooks.append(self.uc.hook_add(UC_HOOK_MEM_WRITE, w_cb, None, w_start, w_end))

        try:
            self.uc.emu_start(addr, EMU_RET_TRAMP, count=max_insns + 10)
        except UcError as exc:
            state["error"] = str(exc)
        finally:
            for h in hooks:
                self.uc.hook_del(h)

        rax = self.uc.reg_read(UC_X86_REG_RAX)
        return {
            "rax": rax,
            "rax_s32": rax - (1 << 32) if (rax & 0xFFFFFFFF) >= 0x80000000 else (rax & 0xFFFFFFFF),
            "steps": state["steps"],
            "hit_limit": state["hit_limit"],
            "error": state["error"],
            "ubsan": state["ubsan"],
        }


def run_unicorn_verification(ko_bytes: bytes, is_selftest: bool = False) -> dict[str, Any]:
    emu = RelocatedKoEmulator(ko_bytes)
    results: dict[str, Any] = {}

    # 1. parse_user_request full dispatch sweep (0x00..0x24, 0xff, 0xffffffff)
    if "parse_user_request" in emu.sym_addrs:
        dispatch_table: dict[str, Any] = {}
        err_wake_cases: dict[str, Any] = {}
        cmds = list(range(0x00, 0x25)) + [0xFF, 0xFFFFFFFF]
        for cmd in cmds:
            emu.reset_runtime(0)
            emu.write_req(cmd=cmd, user_id=0, data=(0x11, 0x22, 0x33, 0x44))
            events: list[dict[str, Any]] = []

            def h_node(uc: Uc, e: RelocatedKoEmulator) -> None:
                fn = e.addr_to_func.get(uc.reg_read(UC_X86_REG_RDI), hex(uc.reg_read(UC_X86_REG_RDI)))
                node = uc.reg_read(UC_X86_REG_RDX)
                name = e.read_cstr(uc.reg_read(UC_X86_REG_RCX))
                events.append({"api": "kthread_create_on_node", "worker": fn, "node": node & 0xFFFFFFFF, "thread_name": name})
                uc.reg_write(UC_X86_REG_RAX, 0x12340000)

            def h_cpu(uc: Uc, e: RelocatedKoEmulator) -> None:
                fn = e.addr_to_func.get(uc.reg_read(UC_X86_REG_RDI), hex(uc.reg_read(UC_X86_REG_RDI)))
                cpu = uc.reg_read(UC_X86_REG_RDX)
                name = e.read_cstr(uc.reg_read(UC_X86_REG_RCX))
                events.append({"api": "kthread_create_on_cpu", "worker": fn, "cpu_arg": cpu, "thread_name": name})
                uc.reg_write(UC_X86_REG_RAX, 0x12340000)

            def h_wake(uc: Uc, _e: RelocatedKoEmulator) -> None:
                events.append({"api": "wake_up_process", "task_ptr": hex(uc.reg_read(UC_X86_REG_RDI))})
                uc.reg_write(UC_X86_REG_RAX, 1)

            res = emu.call_func(
                "parse_user_request",
                (0,),
                stub_handlers={
                    "kthread_create_on_node": h_node,
                    "kthread_create_on_cpu": h_cpu,
                    "wake_up_process": h_wake,
                },
            )
            assert res["error"] is None, f"parse_user_request cmd={cmd:#x} failed: {res}"
            if cmd <= 0x19:
                dispatch_table[f"0x{cmd:02x}"] = events
            else:
                if events:
                    dispatch_table[f"unexpected_0x{cmd:x}"] = events

        # Prove ERR_PTR(-EINVAL = -22) and ERR_PTR(-ENOMEM = -12) handling on CPU-pinned opcodes
        for cmd in (0x02, 0x03, 0x12, 0x13):
            for err_name, err_val in (("EINVAL", (-22) & 0xFFFFFFFFFFFFFFFF), ("ENOMEM", (-12) & 0xFFFFFFFFFFFFFFFF)):
                emu.reset_runtime(0)
                emu.write_req(cmd=cmd, user_id=0, data=(0x11, 0x22, 0x33, 0x44))
                woke = []

                def h_cpu_err(uc: Uc, _e: RelocatedKoEmulator, ev: int = err_val) -> None:
                    uc.reg_write(UC_X86_REG_RAX, ev)

                def h_wake_err(uc: Uc, _e: RelocatedKoEmulator) -> None:
                    woke.append(hex(uc.reg_read(UC_X86_REG_RDI)))
                    uc.reg_write(UC_X86_REG_RAX, 1)

                emu.call_func(
                    "parse_user_request",
                    (0,),
                    stub_handlers={
                        "kthread_create_on_cpu": h_cpu_err,
                        "wake_up_process": h_wake_err,
                    },
                )
                err_wake_cases[f"0x{cmd:02x}_{err_name}_woke_err_ptr"] = bool(woke)

        results["parse_user_request"] = {
            "valid_opcode_count": sum(1 for k, v in dispatch_table.items() if k.startswith("0x") and v),
            "unknown_opcodes_silent_hang": all(
                not k.startswith("unexpected_") for k in dispatch_table
            ),
            "dispatch_map": {
                k: v[0] for k, v in dispatch_table.items() if k.startswith("0x") and v
            },
            "err_ptr_wakeup_hazards": err_wake_cases,
        }

    # 2. mem_read32 store-ordering proof (done=1 BEFORE result!)
    if "mem_read32" in emu.sym_addrs:
        emu.reset_runtime(0)
        emu.write_req(cmd=0x0C, user_id=0, data=(0xFED80010,))
        emu.uc.mem_write(EMU_MMIO_BASE + 0x10, struct.pack("<I", 0xCAFE1234))
        writes: list[dict[str, Any]] = []
        ioremap_calls: list[tuple[int, int]] = []

        def h_ioremap(uc: Uc, _e: RelocatedKoEmulator) -> None:
            ioremap_calls.append((uc.reg_read(UC_X86_REG_RDI), uc.reg_read(UC_X86_REG_RSI)))
            uc.reg_write(UC_X86_REG_RAX, EMU_MMIO_BASE)

        def on_mbox_w(_uc: Uc, _access: int, address: int, size: int, value: int, _ud: Any) -> None:
            writes.append({"offset": address - EMU_MBOX_BASE, "size": size, "value": hex(value)})

        res = emu.call_func(
            "mem_read32",
            (EMU_REQ_BASE,),
            stub_handlers={"ioremap": h_ioremap},
            mem_write_range=(EMU_MBOX_BASE, EMU_MBOX_BASE + 0x20, on_mbox_w),
        )
        mbox = emu.read_mbox(2)
        results["mem_read32"] = {
            "ret": res["rax_s32"],
            "ioremap_args": [(hex(a), hex(s)) for a, s in ioremap_calls],
            "mbox_write_order": writes,
            "done_written_before_result": (
                len(writes) >= 2 and writes[0]["offset"] == 0 and writes[1]["offset"] == 8
            ),
            "mbox": [hex(x) for x in mbox],
        }

    # 3. mem_read64 split 2x readl + page-crossing OOB proof
    if "mem_read64" in emu.sym_addrs:
        emu.reset_runtime(0)
        emu.write_req(cmd=0x0A, user_id=0, data=(0xFED80008,))
        emu.uc.mem_write(EMU_MMIO_BASE + 0x08, struct.pack("<Q", 0x1122334455667788))
        reads: list[dict[str, Any]] = []

        def h_ioremap64(uc: Uc, _e: RelocatedKoEmulator) -> None:
            uc.reg_write(UC_X86_REG_RAX, EMU_MMIO_BASE)

        def on_mmio_r(_uc: Uc, _access: int, address: int, size: int, _value: int, _ud: Any) -> None:
            reads.append({"offset": address - EMU_MMIO_BASE, "size": size})

        res = emu.call_func(
            "mem_read64",
            (EMU_REQ_BASE,),
            stub_handlers={"ioremap": h_ioremap64},
            mem_read_range=(EMU_MMIO_BASE, EMU_MMIO_BASE + 0x2000, on_mmio_r),
        )
        # Page-crossing probe at offset 0xFFC (requires 4 bytes past 0x1000 mapped window)
        emu.reset_runtime(0)
        emu.write_req(cmd=0x0A, user_id=0, data=(0xFED80FFC,))
        cross_reads: list[dict[str, Any]] = []
        cross_map_len: list[int] = []

        def h_ioremap64_cross(uc: Uc, _e: RelocatedKoEmulator) -> None:
            cross_map_len.append(uc.reg_read(UC_X86_REG_RSI))
            uc.reg_write(UC_X86_REG_RAX, EMU_MMIO_BASE)

        def on_mmio_cross(_uc: Uc, _access: int, address: int, size: int, _value: int, _ud: Any) -> None:
            cross_reads.append({"offset": address - EMU_MMIO_BASE, "size": size})

        emu.call_func(
            "mem_read64",
            (EMU_REQ_BASE,),
            stub_handlers={"ioremap": h_ioremap64_cross},
            mem_read_range=(EMU_MMIO_BASE, EMU_MMIO_BASE + 0x2000, on_mmio_cross),
        )
        results["mem_read64"] = {
            "ret": res["rax_s32"],
            "mmio_reads": reads,
            "is_split_two_readl": len(reads) == 2 and all(r["size"] == 4 for r in reads),
            "page_crossing_map_len": hex(cross_map_len[0]) if cross_map_len else None,
            "page_crossing_oob_access": any(r["offset"] + r["size"] > 0x1000 for r in cross_reads),
            "page_crossing_reads": cross_reads,
        }

    # 4. wait_ec_free & wait_obf EAX-clobber infinite-loop proof
    if "wait_ec_free" in emu.sym_addrs and "wait_obf" in emu.sym_addrs:
        ec_proof: dict[str, Any] = {}
        for label, status_byte in (("ibf_clear_0x00", 0x00), ("ibf_stuck_0x02", 0x02), ("floating_bus_0xff", 0xFF)):
            r = emu.call_func(
                "wait_ec_free",
                (),
                max_insns=15000,
                port_in_cb=lambda _u, p, _s, sb=status_byte: sb if p == 0x66 else 0x00,
            )
            ec_proof[f"wait_ec_free_{label}"] = {
                "steps": r["steps"],
                "infinite_loop_hit_cap": r["hit_limit"],
            }
        for label, st66, d62 in (
            ("obf_ready_0x01", 0x01, 0x5A),
            ("obf_stuck_0x00", 0x00, 0x00),
            ("floating_bus_0xff", 0xFF, 0xFF),
        ):
            r = emu.call_func(
                "wait_obf",
                (),
                max_insns=15000,
                port_in_cb=lambda _u, p, _s, s66=st66, v62=d62: s66 if p == 0x66 else v62,
            )
            ec_proof[f"wait_obf_{label}"] = {
                "steps": r["steps"],
                "infinite_loop_hit_cap": r["hit_limit"],
                "returned_byte": hex(r["rax"] & 0xFF),
            }
        results["ec_wait_loops"] = ec_proof

    # 5. EC RAM read/write/banked port traces
    ec_traces: dict[str, Any] = {}
    for fname, cmd, data_tuple in (
        ("Read_ECRAM", 0x14, (0x42,)),
        ("Write_ECRAM", 0x15, (0x42, 0x99)),
        ("Read_ECRAM_BYTE", 0x16, (0x42, 0x03)),
        ("Write_ECRAM_BYTE", 0x17, (0x42, 0x03, 0xAB)),
    ):
        if fname not in emu.sym_addrs:
            continue
        emu.reset_runtime(0)
        emu.write_req(cmd=cmd, user_id=0, data=data_tuple)
        io_trace: list[str] = []

        def ec_in(_u: Uc, port: int, _sz: int) -> int:
            val = 0x01 if port == 0x66 else 0x5C
            io_trace.append(f"IN(0x{port:x})->0x{val:02x}")
            return val

        def ec_out(_u: Uc, port: int, _sz: int, val: int) -> None:
            io_trace.append(f"OUT(0x{port:x},0x{val & 0xFF:02x})")

        r = emu.call_func(fname, (EMU_REQ_BASE,), port_in_cb=ec_in, port_out_cb=ec_out)
        mbox = emu.read_mbox(2)
        ec_traces[fname] = {
            "ret": r["rax_s32"],
            "out_sequence": [t for t in io_trace if t.startswith("OUT(")],
            "mbox": [hex(x) for x in mbox],
        }
    if ec_traces:
        results["ec_port_traces"] = ec_traces

    # 6. rdpci_function & wrpci_function (conventional + extended Intel/AMD bugs)
    if "rdpci_function" in emu.sym_addrs and "wrpci_function" in emu.sym_addrs:
        pci_proof: dict[str, Any] = {}
        # 6a. Conventional rdpci (bus=2, dev=3, fn=4, off=0x10)
        emu.reset_runtime(0)
        emu.write_req(cmd=0x08, user_id=0, data=(2, 3, 4, 0x10))
        cf8_writes: list[int] = []
        r = emu.call_func(
            "rdpci_function",
            (EMU_REQ_BASE,),
            port_out_cb=lambda _u, p, _s, v: cf8_writes.append(v & 0xFFFFFFFF) if p == 0xCF8 else None,
            port_in_cb=lambda _u, p, _s: 0x11223344 if p == 0xCFC else 0,
        )
        pci_proof["rdpci_conventional"] = {
            "cf8": [hex(x) for x in cf8_writes],
            "expected_cf8": hex(0x80000000 | (2 << 16) | (3 << 11) | (4 << 8) | 0x10),
            "mbox": [hex(x) for x in emu.read_mbox(2)],
            "ret": r["rax_s32"],
        }

        # 6b. Extended rdpci on Intel (VID 0x8086): proves missing IN(0xCFC) & 0xDFFFFFFF off-by-one
        emu.reset_runtime(0)
        emu.write_req(cmd=0x08, user_id=0, data=(1, 2, 3, 0x104))
        cfc_reads = []
        ioremap_addrs = []

        def h_ioremap_pci(uc: Uc, _e: RelocatedKoEmulator) -> None:
            ioremap_addrs.append((uc.reg_read(UC_X86_REG_RDI), uc.reg_read(UC_X86_REG_RSI)))
            uc.reg_write(UC_X86_REG_RAX, EMU_MMIO_BASE)

        emu.uc.mem_write(EMU_MMIO_BASE, struct.pack("<I", 0xABCD0123))
        emu.call_func(
            "rdpci_function",
            (EMU_REQ_BASE,),
            stub_handlers={"ioremap": h_ioremap_pci},
            port_in_cb=lambda _u, p, _s: (cfc_reads.append(p), 0x8086)[1] if p == 0xCFC else 0,
            port_out_cb=lambda _u, _p, _s, _v: None,
        )
        pci_proof["rdpci_extended_intel_bug"] = {
            "cfc_in_count": len(cfc_reads),
            "ioremap_phys": hex(ioremap_addrs[0][0]) if ioremap_addrs else None,
            "expected_correct_ecam": hex(0xE0000000 + (1 << 20) + (2 << 15) + (3 << 12) + 0x104),
            "expected_buggy_off_by_one": hex(0xDFFFFFFF + (1 << 20) + (2 << 15) + (3 << 12) + 0x104),
            "intel_branch_unreachable": len(cfc_reads) == 0,
        }

        # 6c. Extended wrpci on Intel (VID 0x8086, PCIEXBAR=0xC0000001): proves decimal multiplier bug
        emu.reset_runtime(0)
        emu.write_req(cmd=0x09, user_id=0, data=(1, 2, 3, 0x104, 0xDEADBEEF))
        last_cf8 = [0]
        wr_intel_addrs: list[int] = []

        def wr_in_intel(_u: Uc, p: int, _s: int) -> int:
            if p != 0xCFC:
                return 0
            if (last_cf8[0] & 0xFF) == 0x00:
                return 0x12348086
            if (last_cf8[0] & 0xFF) == 0x60:
                return 0xC0000001
            return 0

        emu.call_func(
            "wrpci_function",
            (EMU_REQ_BASE,),
            stub_handlers={
                "ioremap": lambda uc, _e: (
                    wr_intel_addrs.append(uc.reg_read(UC_X86_REG_RDI)),
                    uc.reg_write(UC_X86_REG_RAX, EMU_MMIO_BASE),
                )
            },
            port_out_cb=lambda _u, p, _s, v: last_cf8.__setitem__(0, v & 0xFFFFFFFF) if p == 0xCF8 else None,
            port_in_cb=wr_in_intel,
        )
        expected_dec_bug = (0xC0000000 + 1 * 1000000 + 2 * 32000 + 3 * 4000 + 0x104) & 0xFFFFFFFF
        pci_proof["wrpci_extended_intel_decimal_bug"] = {
            "ioremap_phys": hex(wr_intel_addrs[0]) if wr_intel_addrs else None,
            "expected_correct_ecam": hex(0xC0000000 + (1 << 20) + (2 << 15) + (3 << 12) + 0x104),
            "expected_decimal_bug_phys": hex(expected_dec_bug),
            "matches_decimal_bug": bool(wr_intel_addrs) and wr_intel_addrs[0] == expected_dec_bug,
        }

        # 6d. Extended wrpci on AMD (VID 0x1022): proves 0xDFFFFFFF off-by-one
        emu.reset_runtime(0)
        emu.write_req(cmd=0x09, user_id=0, data=(1, 2, 3, 0x104, 0xDEADBEEF))
        wr_amd_addrs: list[int] = []
        emu.call_func(
            "wrpci_function",
            (EMU_REQ_BASE,),
            stub_handlers={
                "ioremap": lambda uc, _e: (
                    wr_amd_addrs.append(uc.reg_read(UC_X86_REG_RDI)),
                    uc.reg_write(UC_X86_REG_RAX, EMU_MMIO_BASE),
                )
            },
            port_out_cb=lambda _u, _p, _s, _v: None,
            port_in_cb=lambda _u, p, _s: 0x1022 if p == 0xCFC else 0,
        )
        pci_proof["wrpci_extended_amd_off_by_one"] = {
            "ioremap_phys": hex(wr_amd_addrs[0]) if wr_amd_addrs else None,
            "expected_buggy_off_by_one": hex(0xDFFFFFFF + (1 << 20) + (2 << 15) + (3 << 12) + 0x104),
            "matches_off_by_one": bool(wr_amd_addrs) and wr_amd_addrs[0] == (0xDFFFFFFF + (1 << 20) + (2 << 15) + (3 << 12) + 0x104),
        }
        results["pci_proofs"] = pci_proof

    # 7. amd_read_special_address32 (0x19) proof
    if "amd_read_special_address32" in emu.sym_addrs:
        emu.reset_runtime(0)
        emu.write_req(cmd=0x19, user_id=0, data=(0x00001234,))
        obs: dict[str, Any] = {}

        def on_priv_amd(uc: Uc, op: bytes, _addr: int) -> None:
            if op == b"\x0f\x32":  # rdmsr
                obs["rcx"] = hex(uc.reg_read(UC_X86_REG_RCX))
                obs["rbx"] = hex(uc.reg_read(UC_X86_REG_RBX))
                obs["rsi"] = hex(uc.reg_read(UC_X86_REG_RSI))
                uc.reg_write(UC_X86_REG_RAX, 0xAABBCCDD)
                uc.reg_write(UC_X86_REG_RDX, 0x11223344)

        r = emu.call_func("amd_read_special_address32", (EMU_REQ_BASE,), priv_insn_cb=on_priv_amd)
        results["amd_read_special_address32"] = {
            "ret": r["rax_s32"],
            "rdmsr_operands": obs,
            "mbox": [hex(x) for x in emu.read_mbox(3)],
        }

    # 8. RdCpuid_kernel uninitialized ECX subleaf proof
    if "RdCpuid_kernel" in emu.sym_addrs:
        emu.reset_runtime(0)
        emu.write_req(cmd=0x12, user_id=0, data=(0x00000007, 0x00000001))
        cpuid_obs: dict[str, Any] = {}

        def on_priv_cpuid(uc: Uc, op: bytes, _addr: int) -> None:
            if op == b"\x0f\xa2":  # cpuid
                cpuid_obs["in_eax"] = hex(uc.reg_read(UC_X86_REG_EAX))
                cpuid_obs["in_rcx"] = hex(uc.reg_read(UC_X86_REG_RCX))
                uc.reg_write(UC_X86_REG_RAX, 0x10)
                uc.reg_write(UC_X86_REG_RBX, 0x20)
                uc.reg_write(UC_X86_REG_RCX, 0x30)
                uc.reg_write(UC_X86_REG_RDX, 0x40)

        r = emu.call_func(
            "RdCpuid_kernel",
            (EMU_REQ_BASE,),
            init_rcx=0xCAFEBABE,
            priv_insn_cb=on_priv_cpuid,
        )
        results["RdCpuid_kernel"] = {
            "ret": r["rax_s32"],
            "cpuid_inputs": cpuid_obs,
            "ecx_uninitialized_stale": cpuid_obs.get("in_rcx") == "0xcafebabe",
            "mbox": [hex(x) for x in emu.read_mbox(5)],
        }

    # 9. MSR / Port I/O / RDTSC / remaining MMIO workers proof
    worker_checks: dict[str, Any] = {}
    if "read_msr" in emu.sym_addrs:
        emu.reset_runtime(0)
        emu.write_req(cmd=0x00, user_id=0, data=(0xC0010064,))
        msr_seen: list[int] = []

        def on_rdmsr(uc: Uc, op: bytes, _addr: int) -> None:
            if op == b"\x0f\x32":
                msr_seen.append(uc.reg_read(UC_X86_REG_RCX))
                uc.reg_write(UC_X86_REG_RAX, 0x11112222)
                uc.reg_write(UC_X86_REG_RDX, 0x33334444)

        r = emu.call_func("read_msr", (EMU_REQ_BASE,), priv_insn_cb=on_rdmsr)
        worker_checks["read_msr"] = {
            "ret": r["rax_s32"],
            "msr": [hex(x) for x in msr_seen],
            "mbox": [hex(x) for x in emu.read_mbox(3)],
        }

    if "write_msr" in emu.sym_addrs:
        emu.reset_runtime(0)
        emu.write_req(cmd=0x01, user_id=0, data=(0xC0010064, 0x55556666, 0x77778888))
        wmsr_seen: list[tuple[str, str, str]] = []

        def on_wrmsr(uc: Uc, op: bytes, _addr: int) -> None:
            if op == b"\x0f\x30":
                wmsr_seen.append((
                    hex(uc.reg_read(UC_X86_REG_RCX)),
                    hex(uc.reg_read(UC_X86_REG_RAX)),
                    hex(uc.reg_read(UC_X86_REG_RDX)),
                ))

        r = emu.call_func("write_msr", (EMU_REQ_BASE,), priv_insn_cb=on_wrmsr)
        worker_checks["write_msr"] = {
            "ret": r["rax_s32"],
            "wrmsr_rcx_rax_rdx": wmsr_seen,
            "mbox_done": emu.read_mbox(1)[0],
        }

    if "ReadIoPortByte" in emu.sym_addrs:
        emu.reset_runtime(0)
        emu.write_req(cmd=0x04, user_id=0, data=(0x2E,))
        r = emu.call_func(
            "ReadIoPortByte",
            (EMU_REQ_BASE,),
            port_in_cb=lambda _u, p, _s: 0xA5 if p == 0x2E else 0,
        )
        worker_checks["ReadIoPortByte"] = {"ret": r["rax_s32"], "mbox": [hex(x) for x in emu.read_mbox(2)]}

    if "WriteIoPortWord" in emu.sym_addrs:
        emu.reset_runtime(0)
        emu.write_req(cmd=0x07, user_id=0, data=(0x2E, 0xBEEF))
        out_obs: list[tuple[str, int, str]] = []
        r = emu.call_func(
            "WriteIoPortWord",
            (EMU_REQ_BASE,),
            port_out_cb=lambda _u, p, s, v: out_obs.append((hex(p), s, hex(v))),
        )
        worker_checks["WriteIoPortWord"] = {"ret": r["rax_s32"], "out": out_obs, "mbox_done": emu.read_mbox(1)[0]}

    if "Rdtsc_kernel" in emu.sym_addrs:
        emu.reset_runtime(0)
        emu.write_req(cmd=0x13, user_id=0, data=(0,))

        def on_rdtsc(uc: Uc, op: bytes, _addr: int) -> None:
            if op == b"\x0f\x31":
                uc.reg_write(UC_X86_REG_RAX, 0x89ABCDEF)
                uc.reg_write(UC_X86_REG_RDX, 0x01234567)

        r = emu.call_func("Rdtsc_kernel", (EMU_REQ_BASE,), priv_insn_cb=on_rdtsc)
        worker_checks["Rdtsc_kernel"] = {"ret": r["rax_s32"], "mbox": [hex(x) for x in emu.read_mbox(2)]}

    if worker_checks:
        results["other_workers"] = worker_checks

    # 10. read() scaled-offset OOB (*off * 8) proof (only when real read() present)
    if "read" in emu.sym_addrs and not is_selftest:
        emu.reset_runtime(0)
        # struct file: private_data at +0xc8 -> EMU_INFO_BASE; struct mmap_info: data at +0 -> EMU_MBOX_BASE
        emu.uc.mem_write(EMU_FILE_BASE + 0xC8, struct.pack("<Q", EMU_INFO_BASE))
        emu.uc.mem_write(EMU_INFO_BASE, struct.pack("<Q", EMU_MBOX_BASE))
        emu.uc.mem_write(EMU_OFF_BASE, struct.pack("<q", 0))
        copy_calls: list[dict[str, Any]] = []

        def h_copy_to_user(uc: Uc, _e: RelocatedKoEmulator) -> None:
            copy_calls.append({
                "dst": hex(uc.reg_read(UC_X86_REG_RDI)),
                "src_offset_from_mbox": uc.reg_read(UC_X86_REG_RSI) - EMU_MBOX_BASE,
                "len": uc.reg_read(UC_X86_REG_RDX),
            })
            uc.reg_write(UC_X86_REG_RAX, 0)

        r1 = emu.call_func(
            "read",
            (EMU_FILE_BASE, EMU_UBUF_BASE, 8, EMU_OFF_BASE),
            stub_handlers={"_copy_to_user": h_copy_to_user},
        )
        r2 = emu.call_func(
            "read",
            (EMU_FILE_BASE, EMU_UBUF_BASE, 8, EMU_OFF_BASE),
            stub_handlers={"_copy_to_user": h_copy_to_user},
        )
        num_users_after = struct.unpack("<I", bytes(emu.uc.mem_read(emu.sym_addrs["num_users"], 4)))[0]
        off_after = struct.unpack("<q", bytes(emu.uc.mem_read(EMU_OFF_BASE, 8)))[0]
        results["read_scaled_offset_oob"] = {
            "call1_ret": r1["rax_s32"],
            "call2_ret": r2["rax_s32"],
            "copy_calls": copy_calls,
            "second_call_scaled_x8": len(copy_calls) == 2 and copy_calls[1]["src_offset_from_mbox"] == 64,
            "num_users_after_two_reads": num_users_after,
            "off_after_two_reads": off_after,
        }

    return results


def _strip_c_comments(src: str) -> str:
    src = re.sub(r"/\*.*?\*/", "", src, flags=re.S)
    return re.sub(r"//[^\n]*", "", src)


def audit_hardened_port_sources(repo_root: Path) -> dict[str, Any]:
    """Read-only comparison against port/kmod/octool_hwio.c & port/hal/octool_hwio.c."""
    kmod_c = (repo_root / "port/kmod/octool_hwio.c").read_text(encoding="utf-8")
    bus_h = (repo_root / "port/kmod/octool_bus_access.h").read_text(encoding="utf-8")
    abi_h = (repo_root / "port/abi/octool_hwio_abi.h").read_text(encoding="utf-8")
    caps_h = (repo_root / "port/abi/octool_hwio_caps.h").read_text(encoding="utf-8")
    hal_c = (repo_root / "port/hal/octool_hwio.c").read_text(encoding="utf-8")

    kmod_code = _strip_c_comments(kmod_c)
    bus_code = _strip_c_comments(bus_h)
    hal_code = _strip_c_comments(hal_c)

    # Compute exact _IOR('O', 0x80, struct octool_hwio_caps) = (2<<30) | (32<<16) | (ord('O')<<8) | 0x80
    expected_caps_ioctl = (2 << 30) | (32 << 16) | (ord("O") << 8) | 0x80

    checks = {
        "hardening_3A_0x19_eopnotsupp": bool(
            re.search(r"#define\s+OCTOOL_LEGACY_UNEXPOSED_AMD_SPECIAL\s+0x19ULL", kmod_code)
            and re.search(r"case\s+OCTOOL_LEGACY_UNEXPOSED_AMD_SPECIAL\s*:\s*rc\s*=\s*-EOPNOTSUPP\s*;", kmod_code)
        ),
        "hardening_3A_no_raw_c0011012_in_kmod": (
            "0xc0011012" not in kmod_code.lower() and "0xc0011012" not in bus_code.lower()
        ),
        "hardening_3A_ec_via_acpi_only": bool(
            "ec_read(" in bus_code
            and "ec_write(" in bus_code
            and "DEFINE_MUTEX(octool_ec_lock)" in bus_code
            and not re.search(r"\b(inb|outb)\s*\([^;]*0x6[26]", kmod_code + bus_code)
        ),
        "hardening_cap_sys_rawio_and_admin_gate": bool(
            "capable(CAP_SYS_RAWIO)" in kmod_code and "capable(CAP_SYS_ADMIN)" in kmod_code
        ),
        "hardening_kref_vma_and_vm_flags": bool(
            "kref_init(&ctx->ref)" in kmod_code
            and "VM_DONTDUMP | VM_DONTEXPAND" in kmod_code
            and "remap_pfn_range(" in kmod_code
        ),
        "hardening_mmio_2page_bounds_and_readq": bool(
            "mmio_map_bounds(" in kmod_code
            and "2UL * PAGE_SIZE" in kmod_code
            and "readq(addr)" in kmod_code
            and "writeq(val, addr)" in kmod_code
        ),
        "hardening_smp_wmb_before_done": bool(
            re.search(r"smp_wmb\(\);\s*WRITE_ONCE\(mbox\[OCTOOL_MBOX_DONE\]", kmod_code)
        ),
        "hardening_msr_safe_and_cpu_online": bool(
            "rdmsr_safe_on_cpu(" in kmod_code
            and "wrmsr_safe_on_cpu(" in kmod_code
            and "cpu_online(cpu)" in kmod_code
        ),
        "hardening_pci_core_cfg_size_trylock": bool(
            "pci_get_domain_bus_and_slot(" in bus_code
            and "pdev->cfg_size" in bus_code
            and "pci_cfg_access_trylock(" in bus_code
        ),
        "hardening_io_port_bounds": bool("0x10000ULL - 1" in kmod_code and "0x10000ULL - 4" in kmod_code),
        "hardening_cpuid_count_subleaf": "cpuid_count(" in kmod_code,
        "hardening_caps_ioctl_only": bool(
            "OCTOOL_HWIO_GET_CAPS_V1" in kmod_code
            and "OCTOOL_HWIO_GET_CAPS_V1" in caps_h
            and "return -ENOTTY;" in kmod_code
        ),
        "parity_mmio_opcodes_0x0a_to_0x11": all(
            f"0x{op:02x}ULL" in abi_h for op in range(0x0A, 0x12)
        ),
        "parity_hal_caps_gate_and_legacy_optin": bool(
            "ioctl(c->fd, OCTOOL_HWIO_GET_CAPS_V1, &caps)" in hal_code
            and "hwio_open_legacy_mmio(" in hal_code
            and "if (h->be[HWIO_FAM_EC] == HWIO_BE_DIRECT)" in hal_code
        ),
        "compat_gap_cpu_cores_count_only": bool(
            re.search(r"case\s+OCTOOL_OP_CPU_CORES\s*:\s*res\s*=\s*num_online_cpus\(\)\s*;", kmod_code)
        ),
    }

    deltas = [
        {
            "area": "ioctl interface",
            "legacy_ko": "unlocked_ioctl=NULL, compat_ioctl=NULL (0 ioctls -> -ENOTTY)",
            "octool_hwio": f"1 read-only additive ioctl OCTOOL_HWIO_GET_CAPS_V1 (_IOR('O', 0x80, 32B) = {expected_caps_ioctl:#010x}); all others -ENOTTY",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "MMIO opcodes 0x0a..0x11 wire layout (success path)",
            "legacy_ko": "96-byte request, 1-page mmap, mbox[0]=1 done, mbox[1]=scalar result, /dev/mydev",
            "octool_hwio": "Identical 96-byte request, 1-page mmap, mbox[0]=1 done, mbox[1]=scalar result, /dev/mydev",
            "classification": "Exact Parity",
        },
        {
            "area": "MMIO read64 atomicity, read32 publish order & page crossing",
            "legacy_ko": "mem_read64 split 2x readl; mem_read32 writes pt[0]=1 BEFORE pt[1]=res; 1-page ioremap OOB on page crossing; no NULL check",
            "octool_hwio": "Single readq/writeq; mmio_map_bounds() maps 2 pages across 4 KiB boundary; NULL -> -ENOMEM; smp_wmb() before WRITE_ONCE(mbox[0])",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "MMIO error completion word encoding",
            "legacy_ko": "Never reports error in mbox[0] (dereferences NULL ioremap or hangs forever)",
            "octool_hwio": "Encodes ((u64)(u32)rc << 32) | 1 in mbox[0]; decoded by port/hal; never fakes success",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "Opcode 0x19 (amd_read_special_address32 / MSR 0xC0011012)",
            "legacy_ko": "Raw rdmsr 0xC0011012 (RBX=addr, RSI=0) without _ASM_EXTABLE -> ring-0 #GP oops on non-AMD/unsupported CPUs; 0 callers in GUI",
            "octool_hwio": "Explicitly returns -EOPNOTSUPP (3.A invariant)",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "ACPI EC & banked EC RAM (0x14..0x17 vs 0x50..0x53)",
            "legacy_ko": "Unlocked raw ports 0x66/0x62 with buggy wait_ec_free/wait_obf (EAX clobber infinite spin, fake 0xFF on missing EC)",
            "octool_hwio": "Strictly ACPI ec_read()/ec_write() under octool_ec_lock mutex, atomic reg 0xFF bank select + abort on bank failure (3.A invariant)",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "ACPI EC non-PNP0C09 / non-first EC boards",
            "legacy_ko": "Hits fixed 0x62/0x66 directly regardless of ACPI EC driver registration (unsafe race)",
            "octool_hwio": "Addresses first Linux ACPI EC only (-ENODEV if no ACPI EC, -EOPNOTSUPP if !CONFIG_ACPI; keep EC via ACPI per 3.A)",
            "classification": "Benign Hardware Compatibility Gap",
        },
        {
            "area": "PCI config space (0x08/0x09 vs 0x40/0x41)",
            "legacy_ko": "Unlocked 0xCF8/0xCFC dword-only; rdpci extended misses IN(0xCFC) + 0xDFFFFFFF off-by-one; wrpci Intel uses decimal 1e6/32000/4000",
            "octool_hwio": "Linux PCI core (1/2/4B, 0x00..0xfff up to pdev->cfg_size, pci_cfg_access_trylock, domain 0)",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "Un-enumerated / hidden PCI BDFs or multi-domain (>0)",
            "legacy_ko": "Domain 0 only (exact parity); raw CF8/CFC can reach un-enumerated BDFs on bus 0..255 without struct pci_dev",
            "octool_hwio": "Domain 0 only via pci_get_domain_bus_and_slot() (-ENODEV if no struct pci_dev); never uses unlocked raw CF8/CFC",
            "classification": "Benign Hardware Compatibility Gap",
        },
        {
            "area": "MSR access (0x00..0x03 vs 0x20/0x21)",
            "legacy_ko": "Raw rdmsr/wrmsr without _ASM_EXTABLE (#GP oops); kthread_create_on_cpu without IS_ERR check (offline CPU oops)",
            "octool_hwio": "rdmsr_safe_on_cpu/wrmsr_safe_on_cpu with explicit online CPU check in user_id and 32-bit MSR bounds",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "CPUID & RDTSC (0x12/0x13 vs 0x23/0x22)",
            "legacy_ko": "RdCpuid_kernel leaves ECX subleaf uninitialized; RdCpuid checks -ENOMEM only; Rdtsc has no IS_ERR check; kthread_create_on_cpu breaks <5.17",
            "octool_hwio": "smp_call_function_single + cpuid_count(leaf, sub) + Kbuild-probed rdtsc/rdtscll + online CPU validation",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "Port I/O (0x04..0x07 vs 0x30..0x35)",
            "legacy_ko": "Byte & word only; truncates port without 16-bit/wrap validation",
            "octool_hwio": "Byte, word & 32-bit dword (superset); validates data0 <= 0x10000 - width",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "CPU cores & topology (0x18 my_processor_cores vs 0x60 OCTOOL_OP_CPU_CORES)",
            "legacy_ko": "Returns num_online_cpus() in pt[1] AND per-CPU topo.core_id array at (u32*)(pt+2) (overflows >1020 CPUs, hotplug-hole buggy)",
            "octool_hwio": "Returns num_online_cpus() in pt[1] only; per-CPU core_id readable unprivileged from /sys/devices/system/cpu/cpuN/topology/core_id",
            "classification": "Benign Hardware Compatibility Gap",
        },
        {
            "area": "Module init/open/read/write/mmap/release/exit lifecycle & privileges",
            "legacy_ko": "No CAP checks; insmod probes 0xFED80000 & open probes 0xFEDC0020 (NULL-deref + vmalloc leak); 1000-slot unlocked globals; read *off*8 OOB; release+myexit double-free",
            "octool_hwio": "CAP_SYS_RAWIO + CAP_SYS_ADMIN gate; per-open kref + mutex ctx; zero init/open MMIO probes; strict 96B write; remap_pfn_range + VM_DONTDUMP|VM_DONTEXPAND",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "SMBus / I2C dedicated kernel transport",
            "legacy_ko": "No SMBus/I2C opcodes or i2c_*/smbus_* imports (only leftover 0xFED80000/0xFEDC0020 probes); GUI drives SMBus via MMIO/IO/PCI",
            "octool_hwio": "No dedicated SMBus opcode; GUI/HAL drives SMBus via hardened MMIO/IO/PCI paths",
            "classification": "Exact Parity",
        },
        {
            "area": "Non-RHEL <6.3 backport detection for vm_flags_set()",
            "legacy_ko": "peter_kernel.ko never touches vma->vm_flags in mmap()",
            "octool_hwio": "Uses RHEL_RELEASE_CODE>=9.5 or LINUX_VERSION_CODE>=6.3 or PK_HAS_VM_FLAGS_SET (Kbuild does not yet compile-probe PK_HAS_VM_FLAGS_SET)",
            "classification": "Benign Hardware Compatibility Gap",
        },
    ]

    return {
        "expected_caps_ioctl_hex": f"0x{expected_caps_ioctl:08x}",
        "checks": checks,
        "all_checks_passed": all(checks.values()),
        "deltas": deltas,
    }


def analyze_ko_file(ko_path: Path, repo_root: Path, is_selftest: bool = False) -> dict[str, Any]:
    data = ko_path.read_bytes()
    return analyze_ko_bytes(data, ko_path.name, repo_root, is_selftest=is_selftest)


def analyze_ko_bytes(
    data: bytes,
    label: str,
    repo_root: Path,
    *,
    is_selftest: bool = False,
) -> dict[str, Any]:
    elf = ELFFile(io.BytesIO(data))
    relocs = build_reloc_map(elf)
    dwarf = resolve_dwarf_info(elf)
    fops = inspect_fops_and_vmops(elf, relocs, dwarf)
    static_info = analyze_functions_static(elf, relocs, dwarf)
    unicorn_info = run_unicorn_verification(data, is_selftest=is_selftest)
    port_audit = audit_hardened_port_sources(repo_root)

    return {
        "schema": "r10-kmod-0-rea-v1",
        "module_name": label,
        "size_bytes": len(data),
        "sha256": sha256_bytes(data),
        "elf_header": {
            "type": elf.header["e_type"],
            "machine": elf.header["e_machine"],
            "section_count": elf.num_sections(),
        },
        "modinfo": parse_modinfo(elf),
        "modversions_count": len(parse_versions(elf)),
        "dwarf_summary": {
            "has_dwarf": dwarf["has_dwarf"],
            "cu_count": len(dwarf["cus"]),
            "cus": dwarf["cus"],
            "subprogram_count": len(dwarf["subprograms"]),
            "inlined_in_parse": dwarf["inlined_in_parse"],
            "structs": {
                k: {"byte_size": v["byte_size"], "member_count": len(v["members"])}
                for k, v in dwarf["structs"].items()
            },
        },
        "fops_vmops": fops,
        "static_analysis": static_info,
        "unicorn_verification": unicorn_info,
        "port_comparison": port_audit,
    }


def build_synthetic_selftest_ko() -> bytes:
    """Build a tiny synthetic ET_REL x86_64 .ko in memory (ZERO proprietary bytes).

    Exercises ELF/modinfo/fops/reloc parsing, Capstone instruction & anomaly
    detectors, and Unicorn dynamic emulation across all key kmod patterns.
    """
    # Section layout:
    # 0: NULL
    # 1: .text
    # 2: .rela.text
    # 3: .rodata (fops 264B, unlocked_ioctl & compat_ioctl zeroed)
    # 4: .rela.rodata
    # 5: .rodata.str1.1
    # 6: .modinfo
    # 7: .bss (user_request[1000] + p_data_addr[1000] + num_users)
    # 8: .symtab
    # 9: .strtab
    # 10: .shstrtab
    str1 = b"name.178\x00"  # +0
    modinfo = (
        b"name=synthetic_kmod0\x00"
        b"version=0.0.1-selftest\x00"
        b"license=GPL\x00"
        b"vermagic=6.8.0-selftest SMP\x00"
    )

    text = bytearray()
    rela_text: list[tuple[int, str, int, int]] = []  # (offset, sym_name, rtype, addend)
    func_defs: list[tuple[str, int, int]] = []  # (name, start, size)

    def add_fn(name: str, body: bytes, rels: list[tuple[int, str, int, int]] | None = None) -> int:
        while len(text) % 16 != 0:
            text.append(0x90)
        start = len(text)
        text.extend(body)
        if rels:
            for roff, sname, rtype, addend in rels:
                rela_text.append((start + roff, sname, rtype, addend))
        func_defs.append((name, start, len(body)))
        return start

    # Synthetic mem_read32: intentionally writes mbox[0]=1 before mbox[1]=val (race pattern)
    # rdi = req; phys = [rdi+0x10]; base = ioremap(phys & ~0xfff, 0x1000);
    # edx = [base + (phys & 0xfff)]; mbox = p_data_addr[0]; [mbox]=1; [mbox+8]=rdx; return 0x4d
    b_mr32 = bytearray()
    r_mr32: list[tuple[int, str, int, int]] = []
    b_mr32 += b"\x53"                                  # push rbx
    b_mr32 += b"\x48\x8b\x5f\x10"                      # mov rbx, [rdi+0x10]
    b_mr32 += b"\x48\x89\xdf"                          # mov rdi, rbx
    b_mr32 += b"\x81\xe3\xff\x0f\x00\x00"              # and ebx, 0xfff
    b_mr32 += b"\x48\x81\xe7\x00\xf0\xff\xff"          # and rdi, ~0xfff
    b_mr32 += b"\xbe\x00\x10\x00\x00"                  # mov esi, 0x1000
    r_mr32.append((len(b_mr32) + 1, "ioremap", R_X86_64_PLT32, -4))
    b_mr32 += b"\xe8\x00\x00\x00\x00"                  # call ioremap
    b_mr32 += b"\x8b\x14\x18"                          # mov edx, dword ptr [rax+rbx]
    r_mr32.append((len(b_mr32) + 3, "p_data_addr", R_X86_64_PC32, -4))
    b_mr32 += b"\x48\x8b\x05\x00\x00\x00\x00"          # mov rax, [rip+p_data_addr]
    b_mr32 += b"\x48\xc7\x00\x01\x00\x00\x00"          # mov qword ptr [rax], 1
    b_mr32 += b"\x48\x89\x50\x08"                      # mov qword ptr [rax+8], rdx
    b_mr32 += b"\xb8\x4d\x00\x00\x00"                  # mov eax, 0x4d
    b_mr32 += b"\x5b\xc3"                              # pop rbx; ret
    add_fn("mem_read32", bytes(b_mr32), r_mr32)

    # Synthetic mem_read64: split 2x readl pattern
    b_mr64 = bytearray()
    r_mr64: list[tuple[int, str, int, int]] = []
    b_mr64 += b"\x53"                                  # push rbx
    b_mr64 += b"\x48\x8b\x5f\x10"                      # mov rbx, [rdi+0x10]
    b_mr64 += b"\x48\x89\xdf"                          # mov rdi, rbx
    b_mr64 += b"\x81\xe3\xff\x0f\x00\x00"              # and ebx, 0xfff
    b_mr64 += b"\x48\x81\xe7\x00\xf0\xff\xff"          # and rdi, ~0xfff
    b_mr64 += b"\xbe\x00\x10\x00\x00"                  # mov esi, 0x1000
    r_mr64.append((len(b_mr64) + 1, "ioremap", R_X86_64_PLT32, -4))
    b_mr64 += b"\xe8\x00\x00\x00\x00"                  # call ioremap
    b_mr64 += b"\x48\x01\xc3"                          # add rbx, rax
    b_mr64 += b"\x8b\x13"                              # mov edx, dword ptr [rbx]
    b_mr64 += b"\x8b\x4b\x04"                          # mov ecx, dword ptr [rbx+4]
    b_mr64 += b"\x48\xc1\xe1\x20"                      # shl rcx, 0x20
    b_mr64 += b"\x48\x09\xca"                          # or rdx, rcx
    r_mr64.append((len(b_mr64) + 3, "p_data_addr", R_X86_64_PC32, -4))
    b_mr64 += b"\x48\x8b\x05\x00\x00\x00\x00"          # mov rax, [rip+p_data_addr]
    b_mr64 += b"\x48\x89\x50\x08"                      # mov [rax+8], rdx
    b_mr64 += b"\x48\xc7\x00\x01\x00\x00\x00"          # mov [rax], 1
    b_mr64 += b"\xb8\x4d\x00\x00\x00"                  # mov eax, 0x4d
    b_mr64 += b"\x5b\xc3"                              # pop rbx; ret
    add_fn("mem_read64", bytes(b_mr64), r_mr64)

    # Synthetic wait_ec_free (with intentional eax-clobber loop pattern for detector selftest)
    b_wef = bytearray()
    b_wef += b"\xba\x66\x00\x00\x00"                   # mov edx, 0x66
    b_wef += b"\x48\x31\xc0"                           # xor rax, rax
    b_wef += b"\xec"                                   # in al, dx
    b_wef += b"\xa8\x02"                               # test al, 2
    j_exit1 = len(b_wef)
    b_wef += b"\x74\x00"                               # je exit
    b_wef += b"\xb8\xe8\x03\x00\x00"                   # mov eax, 0x3e8
    loop_wef = len(b_wef)
    b_wef += b"\x85\xc0"                               # test eax, eax
    j_exit2 = len(b_wef)
    b_wef += b"\x74\x00"                               # je exit
    b_wef += b"\xba\x66\x00\x00\x00"                   # mov edx, 0x66
    b_wef += b"\x48\x31\xc0"                           # xor rax, rax
    b_wef += b"\xec"                                   # in al, dx
    b_wef += b"\x89\xc2"                               # mov edx, eax
    b_wef += b"\x83\xe8\x01"                           # sub eax, 1
    b_wef += b"\x83\xe2\x02"                           # and edx, 2
    b_wef += bytes([0x75, (loop_wef - (len(b_wef) + 2)) & 0xFF])  # jne loop
    exit_wef = len(b_wef)
    b_wef[j_exit1 + 1] = (exit_wef - (j_exit1 + 2)) & 0xFF
    b_wef[j_exit2 + 1] = (exit_wef - (j_exit2 + 2)) & 0xFF
    b_wef += b"\x31\xc0\xc3"                           # xor eax, eax; ret
    add_fn("wait_ec_free", bytes(b_wef))

    # Synthetic wait_obf (with intentional eax-clobber loop pattern)
    b_wobf = bytearray()
    b_wobf += b"\xba\x66\x00\x00\x00"                  # mov edx, 0x66
    b_wobf += b"\x48\x31\xc0"                          # xor rax, rax
    b_wobf += b"\xec"                                  # in al, dx
    b_wobf += b"\xa8\x01"                              # test al, 1
    j_rd1 = len(b_wobf)
    b_wobf += b"\x75\x00"                              # jne read_62
    b_wobf += b"\xb8\xe8\x03\x00\x00"                  # mov eax, 0x3e8
    loop_wobf = len(b_wobf)
    b_wobf += b"\xba\x66\x00\x00\x00"                  # mov edx, 0x66
    b_wobf += b"\x48\x31\xc0"                          # xor rax, rax
    b_wobf += b"\xec"                                  # in al, dx
    b_wobf += b"\x89\xc2"                              # mov edx, eax
    b_wobf += b"\x83\xe8\x01"                          # sub eax, 1
    j_rd2 = len(b_wobf)
    b_wobf += b"\x74\x00"                              # je read_62
    b_wobf += b"\x83\xe2\x01"                          # and edx, 1
    b_wobf += bytes([0x74, (loop_wobf - (len(b_wobf) + 2)) & 0xFF])  # je loop
    read_62 = len(b_wobf)
    b_wobf[j_rd1 + 1] = (read_62 - (j_rd1 + 2)) & 0xFF
    b_wobf[j_rd2 + 1] = (read_62 - (j_rd2 + 2)) & 0xFF
    b_wobf += b"\xba\x62\x00\x00\x00"                  # mov edx, 0x62
    b_wobf += b"\x48\x31\xc0"                          # xor rax, rax
    b_wobf += b"\xec"                                  # in al, dx
    b_wobf += b"\xc3"                                  # ret
    add_fn("wait_obf", bytes(b_wobf))

    # Synthetic amd_read_special_address32: rbx=[rdi+0x10], rsi=0, rcx=0xc0011012, rdmsr
    b_amd = bytearray()
    r_amd: list[tuple[int, str, int, int]] = []
    b_amd += b"\x53"                                   # push rbx
    b_amd += b"\x48\x8b\x5f\x10"                       # mov rbx, [rdi+0x10]
    b_amd += b"\x31\xf6"                               # xor esi, esi
    b_amd += b"\xb9\x12\x10\x01\xc0"                   # mov ecx, 0xc0011012
    b_amd += b"\x0f\x32"                               # rdmsr
    b_amd += b"\x89\xc1"                               # mov ecx, eax
    r_amd.append((len(b_amd) + 3, "p_data_addr", R_X86_64_PC32, -4))
    b_amd += b"\x48\x8b\x05\x00\x00\x00\x00"           # mov rax, [rip+p_data_addr]
    b_amd += b"\x48\x89\x48\x08"                       # mov [rax+8], rcx
    b_amd += b"\x48\x89\x50\x10"                       # mov [rax+0x10], rdx
    b_amd += b"\x48\xc7\x00\x01\x00\x00\x00"           # mov [rax], 1
    b_amd += b"\xb8\x4d\x00\x00\x00"                   # mov eax, 0x4d
    b_amd += b"\x5b\xc3"                               # pop rbx; ret
    add_fn("amd_read_special_address32", bytes(b_amd), r_amd)

    # Synthetic RdCpuid_kernel: leaves ECX stale
    b_cpuid = bytearray()
    r_cpuid: list[tuple[int, str, int, int]] = []
    b_cpuid += b"\x53"                                 # push rbx
    b_cpuid += b"\x48\x8b\x47\x10"                     # mov rax, [rdi+0x10]
    b_cpuid += b"\x0f\xa2"                             # cpuid
    b_cpuid += b"\x41\x89\xc0"                         # mov r8d, eax
    b_cpuid += b"\x41\x89\xd9"                         # mov r9d, ebx
    b_cpuid += b"\x41\x89\xca"                         # mov r10d, ecx
    b_cpuid += b"\x41\x89\xd3"                         # mov r11d, edx
    r_cpuid.append((len(b_cpuid) + 3, "p_data_addr", R_X86_64_PC32, -4))
    b_cpuid += b"\x48\x8b\x05\x00\x00\x00\x00"         # mov rax, [rip+p_data_addr]
    b_cpuid += b"\x4c\x89\x40\x08"                     # mov [rax+8], r8
    b_cpuid += b"\x4c\x89\x48\x10"                     # mov [rax+0x10], r9
    b_cpuid += b"\x4c\x89\x50\x18"                     # mov [rax+0x18], r10
    b_cpuid += b"\x4c\x89\x58\x20"                     # mov [rax+0x20], r11
    b_cpuid += b"\x48\xc7\x00\x01\x00\x00\x00"         # mov [rax], 1
    b_cpuid += b"\xb8\x4d\x00\x00\x00"                 # mov eax, 0x4d
    b_cpuid += b"\x5b\xc3"                             # pop rbx; ret
    add_fn("RdCpuid_kernel", bytes(b_cpuid), r_cpuid)

    # Minimal fops stubs (open, read, write, mmap, release)
    for nm in ("open", "read", "write", "mmap", "release"):
        add_fn(nm, b"\x31\xc0\xc3")  # xor eax, eax; ret

    # Build .rodata (fops = 264 zero bytes with 5 callbacks, unlocked_ioctl & compat_ioctl NULL)
    rodata = b"\x00" * 264
    rela_rodata = [
        (16, "read", R_X86_64_64, 0),
        (24, "write", R_X86_64_64, 0),
        (88, "mmap", R_X86_64_64, 0),
        (104, "open", R_X86_64_64, 0),
        (120, "release", R_X86_64_64, 0),
    ]

    # Build .strtab and .symtab
    strtab = bytearray(b"\x00")
    str_off_map: dict[str, int] = {}

    def add_str(s: str) -> int:
        if s in str_off_map:
            return str_off_map[s]
        off = len(strtab)
        strtab.extend(s.encode("ascii") + b"\x00")
        str_off_map[s] = off
        return off

    # Symbols: idx 0 = NULL; local symbols first (sh_info = first global)
    # Local: fops (.rodata, sec 3)
    # Global: functions (.text, sec 1), user_request/p_data_addr/num_users (.bss, sec 7), ioremap (UNDEF)
    syms: list[tuple[int, int, int, int, int, int]] = []
    sym_idx: dict[str, int] = {}

    def add_sym(name: str, bind: int, stype: int, shndx: int, val: int, sz: int) -> int:
        idx = len(syms)
        syms.append((add_str(name) if name else 0, (bind << 4) | stype, 0, shndx, val, sz))
        if name:
            sym_idx[name] = idx
        return idx

    add_sym("", 0, 0, 0, 0, 0)                      # 0: NULL
    add_sym("fops", 0, 1, 3, 0, 264)                # 1: LOCAL STT_OBJECT in .rodata
    first_global = len(syms)
    for fn, off, sz in func_defs:
        add_sym(fn, 1, 2, 1, off, sz)               # GLOBAL STT_FUNC in .text
    add_sym("user_request", 1, 1, 7, 0x0, 8000)     # GLOBAL STT_OBJECT in .bss
    add_sym("p_data_addr", 1, 1, 7, 0x2000, 8000)   # GLOBAL STT_OBJECT in .bss
    add_sym("num_users", 1, 1, 7, 0x4000, 4)        # GLOBAL STT_OBJECT in .bss
    add_sym("ioremap", 1, 0, 0, 0, 0)               # GLOBAL UNDEF

    symtab_bytes = b"".join(struct.pack("<IBBHQQ", *s) for s in syms)
    rela_text_bytes = b"".join(
        struct.pack("<QQq", off, (sym_idx[sn] << 32) | rt, addend)
        for off, sn, rt, addend in rela_text
    )
    rela_rodata_bytes = b"".join(
        struct.pack("<QQq", off, (sym_idx[sn] << 32) | rt, addend)
        for off, sn, rt, addend in rela_rodata
    )

    shstrtab = bytearray(b"\x00")
    shstr_map: dict[str, int] = {}

    def add_shstr(s: str) -> int:
        if s in shstr_map:
            return shstr_map[s]
        off = len(shstrtab)
        shstrtab.extend(s.encode("ascii") + b"\x00")
        shstr_map[s] = off
        return off

    # Assemble ELF64 ET_REL file
    sec_specs = [
        ("", 0, 0, b"", 0, 0, 0, 0),
        (".text", 1, 6, bytes(text), 0, 0, 16, 0),
        (".rela.text", 4, 0x40, rela_text_bytes, 8, 1, 8, 24),
        (".rodata", 1, 2, rodata, 0, 0, 8, 0),
        (".rela.rodata", 4, 0x40, rela_rodata_bytes, 8, 3, 8, 24),
        (".rodata.str1.1", 1, 0x32, str1, 0, 0, 1, 0),
        (".modinfo", 1, 2, modinfo, 0, 0, 1, 0),
        (".bss", 8, 3, b"", 0, 0, 16, 0),
        (".symtab", 2, 0, symtab_bytes, 9, first_global, 8, 24),
        (".strtab", 3, 0, bytes(strtab), 0, 0, 1, 0),
        (".shstrtab", 3, 0, b"", 0, 0, 1, 0),
    ]
    for nm, *_ in sec_specs:
        if nm:
            add_shstr(nm)
    sec_specs[-1] = (".shstrtab", 3, 0, bytes(shstrtab), 0, 0, 1, 0)

    ehdr_size = 64
    out = bytearray(ehdr_size)
    shdrs = []
    for nm, shtype, shflags, payload, shlink, shinfo, shalign, shentsize in sec_specs:
        if shtype == 0:
            shdrs.append(struct.pack("<IIQQQQIIQQ", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0))
            continue
        if shtype == 8:  # .bss (SHT_NOBITS)
            sh_off = len(out)
            sh_sz = 0x4100
        else:
            if shalign > 1 and len(out) % shalign:
                out.extend(b"\x00" * (shalign - (len(out) % shalign)))
            sh_off = len(out)
            out.extend(payload)
            sh_sz = len(payload)
        shdrs.append(
            struct.pack(
                "<IIQQQQIIQQ",
                shstr_map[nm],
                shtype,
                shflags,
                0,
                sh_off,
                sh_sz,
                shlink,
                shinfo,
                shalign,
                shentsize,
            )
        )

    if len(out) % 8:
        out.extend(b"\x00" * (8 - (len(out) % 8)))
    shoff = len(out)
    for sh in shdrs:
        out.extend(sh)

    ehdr = struct.pack(
        "<16sHHIQQQIHHHHHH",
        b"\x7fELF\x02\x01\x01\x00" + b"\x00" * 8,
        1,        # ET_REL
        62,       # EM_X86_64
        1,        # EV_CURRENT
        0,        # e_entry
        0,        # e_phoff
        shoff,    # e_shoff
        0,        # e_flags
        ehdr_size,
        0,
        0,
        64,       # e_shentsize
        len(shdrs),
        len(shdrs) - 1,  # e_shstrndx
    )
    out[:ehdr_size] = ehdr
    return bytes(out)


def run_selftest(repo_root: Path) -> dict[str, Any]:
    syn = build_synthetic_selftest_ko()
    rep = analyze_ko_bytes(syn, "synthetic_kmod0.ko", repo_root, is_selftest=True)

    # Assert ELF & fops checks
    assert rep["elf_header"]["type"] == "ET_REL"
    assert rep["modinfo"]["name"] == ["synthetic_kmod0"]
    assert rep["fops_vmops"]["fops"]["unlocked_ioctl_null"] is True
    assert rep["fops_vmops"]["fops"]["compat_ioctl_null"] is True
    assert rep["fops_vmops"]["exported_kernel_symbol_count"] == 0

    # Assert Capstone static detectors caught synthetic anomalies
    fn_map = {f["name"]: f for f in rep["static_analysis"]["functions"]}
    assert fn_map["mem_read32"]["done_before_result"] is True
    assert fn_map["mem_read64"]["split_readl_64"] is True
    assert "inline_asm_clobbers_eax_loop_counter_infinite_spin" in fn_map["wait_ec_free"]["ec_anomalies"]
    assert "inline_asm_clobbers_eax_loop_counter_infinite_spin" in fn_map["wait_obf"]["ec_anomalies"]
    assert "0xc0011012" in fn_map["amd_read_special_address32"]["msr_constants"]

    # Assert Unicorn dynamic proofs
    uv = rep["unicorn_verification"]
    assert uv["mem_read32"]["done_written_before_result"] is True
    assert uv["mem_read32"]["ret"] == 0x4D
    assert uv["mem_read64"]["is_split_two_readl"] is True
    assert uv["mem_read64"]["page_crossing_oob_access"] is True
    assert uv["ec_wait_loops"]["wait_ec_free_ibf_clear_0x00"]["infinite_loop_hit_cap"] is False
    assert uv["ec_wait_loops"]["wait_ec_free_ibf_stuck_0x02"]["infinite_loop_hit_cap"] is True
    assert uv["ec_wait_loops"]["wait_obf_obf_stuck_0x00"]["infinite_loop_hit_cap"] is True
    assert uv["ec_wait_loops"]["wait_obf_floating_bus_0xff"]["returned_byte"] == "0xff"
    assert uv["amd_read_special_address32"]["rdmsr_operands"]["rcx"] == "0xc0011012"
    assert uv["RdCpuid_kernel"]["ecx_uninitialized_stale"] is True

    # Assert real hardened port source checks (3.A & parity)
    assert rep["port_comparison"]["all_checks_passed"] is True, rep["port_comparison"]["checks"]
    return rep


def verify_real_module_invariants(rep: dict[str, Any]) -> None:
    assert rep["fops_vmops"]["fops"]["unlocked_ioctl_null"] is True
    assert rep["fops_vmops"]["fops"]["compat_ioctl_null"] is True
    assert rep["fops_vmops"]["exported_kernel_symbol_count"] == 0
    assert rep["static_analysis"]["unique_function_count"] == 45
    assert rep["static_analysis"]["special_sections"]["__ex_table"] == 0
    assert rep["static_analysis"]["import_categories"]["locking_sync"] == []
    assert rep["static_analysis"]["import_categories"]["delay_sleep"] == []
    assert rep["static_analysis"]["import_categories"]["smbus_i2c"] == []
    assert rep["static_analysis"]["import_categories"]["acpi_ec"] == []
    assert rep["static_analysis"]["import_categories"]["pci_core"] == []

    uv = rep["unicorn_verification"]
    assert uv["parse_user_request"]["valid_opcode_count"] == 26
    assert uv["parse_user_request"]["unknown_opcodes_silent_hang"] is True
    assert uv["parse_user_request"]["err_ptr_wakeup_hazards"]["0x02_EINVAL_woke_err_ptr"] is True
    assert uv["parse_user_request"]["err_ptr_wakeup_hazards"]["0x03_EINVAL_woke_err_ptr"] is True
    assert uv["parse_user_request"]["err_ptr_wakeup_hazards"]["0x12_EINVAL_woke_err_ptr"] is True
    assert uv["parse_user_request"]["err_ptr_wakeup_hazards"]["0x12_ENOMEM_woke_err_ptr"] is False
    assert uv["parse_user_request"]["err_ptr_wakeup_hazards"]["0x13_EINVAL_woke_err_ptr"] is True
    assert uv["mem_read32"]["done_written_before_result"] is True
    assert uv["mem_read64"]["is_split_two_readl"] is True
    assert uv["mem_read64"]["page_crossing_oob_access"] is True
    assert uv["ec_wait_loops"]["wait_ec_free_ibf_stuck_0x02"]["infinite_loop_hit_cap"] is True
    assert uv["ec_wait_loops"]["wait_obf_obf_stuck_0x00"]["infinite_loop_hit_cap"] is True
    assert uv["ec_wait_loops"]["wait_obf_floating_bus_0xff"]["returned_byte"] == "0xff"
    assert uv["pci_proofs"]["rdpci_extended_intel_bug"]["intel_branch_unreachable"] is True
    assert uv["pci_proofs"]["wrpci_extended_intel_decimal_bug"]["matches_decimal_bug"] is True
    assert uv["pci_proofs"]["wrpci_extended_amd_off_by_one"]["matches_off_by_one"] is True
    assert uv["amd_read_special_address32"]["rdmsr_operands"] == {
        "rcx": "0xc0011012",
        "rbx": "0x1234",
        "rsi": "0x0",
    }
    assert uv["RdCpuid_kernel"]["ecx_uninitialized_stale"] is True
    assert uv["read_scaled_offset_oob"]["second_call_scaled_x8"] is True
    assert rep["port_comparison"]["all_checks_passed"] is True


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--kmod-dir", type=Path, help="Directory containing *.ko files (inspects sorted index [0])")
    mode.add_argument("--selftest", action="store_true", help="Run CI-safe synthetic ET_REL + hardened-port self-test")
    parser.add_argument("--repo-root", type=Path, default=REPO_ROOT_DEFAULT, help="Repository root containing port/")
    parser.add_argument("--json", type=Path, help="Optional output path for structured JSON report")
    args = parser.parse_args()

    repo_root = args.repo_root.resolve()
    if args.selftest:
        rep = run_selftest(repo_root)
        summary = {
            "mode": "selftest",
            "passed": True,
            "synthetic_functions": rep["static_analysis"]["unique_function_count"],
            "hardening_checks_passed": sum(rep["port_comparison"]["checks"].values()),
            "hardening_checks_total": len(rep["port_comparison"]["checks"]),
            "caps_ioctl": rep["port_comparison"]["expected_caps_ioctl_hex"],
        }
    else:
        ko_dir = args.kmod_dir.resolve()
        kos = sorted(ko_dir.glob("*.ko"), key=lambda p: p.name)
        if not kos:
            print(f"ERROR: no *.ko files found under {ko_dir}", file=sys.stderr)
            return 2
        target_ko = kos[0]
        rep = analyze_ko_file(target_ko, repo_root, is_selftest=False)
        verify_real_module_invariants(rep)
        summary = {
            "mode": "kmod-dir",
            "passed": True,
            "sorted_ko_files": [p.name for p in kos],
            "target_index_0": target_ko.name,
            "sha256": rep["sha256"],
            "vermagic": rep["modinfo"].get("vermagic", [""])[0].strip(),
            "unique_functions": rep["static_analysis"]["unique_function_count"],
            "exported_kernel_symbols": rep["fops_vmops"]["exported_kernel_symbol_count"],
            "ioctl_count": len(rep["fops_vmops"]["ioctl_numbers"]),
            "dispatch_opcodes": rep["unicorn_verification"]["parse_user_request"]["valid_opcode_count"],
            "hardening_checks_passed": sum(rep["port_comparison"]["checks"].values()),
            "hardening_checks_total": len(rep["port_comparison"]["checks"]),
        }

    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_bytes((json.dumps(rep, indent=2) + "\n").encode("utf-8"))

    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

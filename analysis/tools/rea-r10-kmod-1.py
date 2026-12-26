#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Deep REA + Capstone + Unicorn x86_64 verification tool for octool-linux
sorted *.ko index [1] (`peter_kernel_new.ko`, Linux 6.17.0-14-generic).

Modes:
  --kmod-dir <dir>   Inspect sorted *.ko[index] (default index 1 =
                     peter_kernel_new.ko) using pyelftools + capstone + unicorn:
                     disassemble every function, map all ioctl slots & 26 write
                     opcodes, inventory MSR/PCI/MMIO/IO-port/SMBus/ACPI-EC ops,
                     lock/atomic/barrier ordering, retry/delay loops, and error
                     codes, execute 16 dynamic Unicorn x86_64 proofs against the
                     relocated module code, and compare against port/kmod and
                     port/hal sources (strictly read-only).
  --selftest         CI-safe self-test requiring NO private octool-linux/
                     binaries and embedding ZERO raw binary slices from any
                     shipped .ko: builds minimal synthetic x86_64 ET_REL objects
                     in memory, exercises pyelftools + capstone + unicorn +
                     mutation detectors, and checks port/ 3.A hardening rules.
  --json <path>      Optional JSON report output path.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import re
import struct
import sys
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple

try:
    from elftools.elf.elffile import ELFFile
    from elftools.elf.relocation import RelocationSection
    HAVE_ELFTOOLS = True
except ImportError:
    HAVE_ELFTOOLS = False

try:
    from capstone import CS_ARCH_X86, CS_MODE_64, Cs
    HAVE_CAPSTONE = True
except ImportError:
    HAVE_CAPSTONE = False

try:
    from unicorn import (
        UC_ARCH_X86,
        UC_HOOK_CODE,
        UC_HOOK_INSN,
        UC_HOOK_MEM_READ,
        UC_HOOK_MEM_WRITE,
        UC_MODE_64,
        UC_PROT_ALL,
        Uc,
    )
    from unicorn.x86_const import (
        UC_X86_INS_CPUID,
        UC_X86_INS_IN,
        UC_X86_INS_OUT,
        UC_X86_REG_GS_BASE,
        UC_X86_REG_R8,
        UC_X86_REG_R9,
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
    HAVE_UNICORN = True
except ImportError:
    HAVE_UNICORN = False


TARGET_KMOD_INDEX = 1
EXPECTED_KMOD1_NAME = "peter_kernel_new.ko"
EXPECTED_KMOD1_SHA256 = (
    "405b5a59b1a80a21e246f9cae90c112a232574978097a0aeaaafb8f71581322f"
)
EXPECTED_KMOD1_SIZE = 531808

# Relocation type constants for x86_64 ET_REL
R_X86_64_64 = 1
R_X86_64_PC32 = 2
R_X86_64_PLT32 = 4
R_X86_64_32 = 10
R_X86_64_32S = 11

# Kernel API taxonomy for static import/call audits
LOCK_SYMBOL_PREFIXES = (
    "spin_",
    "_raw_spin_",
    "mutex_",
    "__mutex_",
    "down",
    "up",
    "rcu_read_",
    "pci_cfg_access_",
    "rwlock",
    "seqlock",
)
DELAY_SYMBOL_NAMES = {
    "__const_udelay",
    "__udelay",
    "__ndelay",
    "udelay",
    "mdelay",
    "ndelay",
    "msleep",
    "msleep_interruptible",
    "usleep_range",
    "usleep_range_state",
    "ssleep",
    "schedule",
    "schedule_timeout",
    "cond_resched",
    "__cond_resched",
}
SMBUS_SYMBOL_PREFIXES = ("i2c_", "smbus_", "__i2c_")
CAP_SYMBOL_NAMES = {"capable", "ns_capable", "security_locked_down"}
ACPI_EC_SYMBOL_NAMES = {"ec_read", "ec_write", "ec_transaction"}
PCI_CORE_PREFIXES = ("pci_get_", "pci_read_config_", "pci_write_config_", "pci_bus_")
MSR_SAFE_NAMES = {
    "rdmsr_safe_on_cpu",
    "wrmsr_safe_on_cpu",
    "rdmsr_safe",
    "wrmsr_safe",
}

EXPECTED_DISPATCH_TABLE: Dict[int, Tuple[str, str, Optional[int], str]] = {
    # cmd: (worker_func, kthread_api, cpu_req_offset_or_None, thread_name)
    0x00: ("read_msr", "kthread_create_on_node", None, "name.178"),
    0x01: ("write_msr", "kthread_create_on_node", None, "name.178"),
    0x02: ("RdmsrTx_kernel", "kthread_create_on_cpu", 0x18, "name.178"),
    0x03: ("WrmsrTx_kernel", "kthread_create_on_cpu", 0x28, "name.78"),
    0x04: ("ReadIoPortByte", "kthread_create_on_node", None, "name.178"),
    0x05: ("WriteIoPortByte", "kthread_create_on_node", None, "name.178"),
    0x06: ("ReadIoPortWord", "kthread_create_on_node", None, "name.178"),
    0x07: ("WriteIoPortWord", "kthread_create_on_node", None, "name.178"),
    0x08: ("rdpci_function", "kthread_create_on_node", None, "name.178"),
    0x09: ("wrpci_function", "kthread_create_on_node", None, "name.178"),
    0x0A: ("mem_read64", "kthread_create_on_node", None, "name.178"),
    0x0B: ("mem_write64", "kthread_create_on_node", None, "name.178"),
    0x0C: ("mem_read32", "kthread_create_on_node", None, "name.178"),
    0x0D: ("mem_write32", "kthread_create_on_node", None, "name.178"),
    0x0E: ("mem_read16", "kthread_create_on_node", None, "name.178"),
    0x0F: ("mem_write16", "kthread_create_on_node", None, "name.178"),
    0x10: ("mem_read8", "kthread_create_on_node", None, "name.178"),
    0x11: ("mem_write8", "kthread_create_on_node", None, "name.178"),
    0x12: ("RdCpuid_kernel", "kthread_create_on_cpu", 0x18, "name.555"),
    0x13: ("Rdtsc_kernel", "kthread_create_on_cpu", 0x10, "name.178"),
    0x14: ("Read_ECRAM", "kthread_create_on_node", None, "name.178"),
    0x15: ("Write_ECRAM", "kthread_create_on_node", None, "name.178"),
    0x16: ("Read_ECRAM_BYTE", "kthread_create_on_node", None, "name.178"),
    0x17: ("Write_ECRAM_BYTE", "kthread_create_on_node", None, "name.178"),
    0x18: ("my_processor_cores", "kthread_create_on_node", None, "name.178"),
    0x19: ("amd_read_special_address32", "kthread_create_on_node", None, "name.178"),
}


def _align_up(val: int, align: int = 0x1000) -> int:
    return (val + align - 1) & ~(align - 1)


def _read_cstr_from_buf(buf: bytes, off: int) -> str:
    if off < 0 or off >= len(buf):
        return ""
    end = buf.find(b"\x00", off)
    if end == -1:
        end = len(buf)
    raw = buf[off:end]
    # Strip Linux KERN_* prefix (\x01 + digit) for display readability
    if len(raw) >= 2 and raw[0] == 1 and 48 <= raw[1] <= 57:
        prefix = f"<KERN_{chr(raw[1])}>"
        body = raw[2:].decode("utf-8", "replace")
        return prefix + body
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError:
        return f"<hex:{raw[:32].hex()}>"


# ---------------------------------------------------------------------------
# Stage 1 & 2: Static ELF + DWARF + Relocation + Capstone Disassembly Engine
# ---------------------------------------------------------------------------

def _collect_relocs(elf: "ELFFile") -> Dict[int, List[Dict[str, Any]]]:
    relocs_by_sec: Dict[int, List[Dict[str, Any]]] = {}
    for sec in elf.iter_sections():
        if not isinstance(sec, RelocationSection):
            continue
        symtab = elf.get_section(sec["sh_link"])
        tgt_idx = sec["sh_info"]
        out = relocs_by_sec.setdefault(tgt_idx, [])
        for rel in sec.iter_relocations():
            sym = symtab.get_symbol(rel["r_info_sym"])
            shndx = sym["st_shndx"]
            sname = sym.name
            if not sname and isinstance(shndx, int):
                sname = elf.get_section(shndx).name
            addend = rel["r_addend"] if rel.is_RELA() else 0
            str_val = ""
            if isinstance(shndx, int):
                ref_sec = elf.get_section(shndx)
                if ref_sec.name.startswith(".rodata.str"):
                    str_val = _read_cstr_from_buf(ref_sec.data(), sym["st_value"] + addend)
            out.append({
                "offset": rel["r_offset"],
                "type": rel["r_info_type"],
                "symbol": sname,
                "sym_shndx": shndx if isinstance(shndx, int) else str(shndx),
                "sym_val": sym["st_value"],
                "addend": addend,
                "string": str_val,
            })
    return relocs_by_sec


def _extract_dwarf_metadata(elf: "ELFFile") -> Dict[str, Any]:
    meta: Dict[str, Any] = {
        "has_dwarf": False,
        "comp_units": [],
        "subprograms": {},
        "inlined_map": {},
        "structs": {},
    }
    if not elf.has_dwarf_info():
        return meta
    meta["has_dwarf"] = True
    wanted_structs = {
        "_MY_REQUEST",
        "mmap_info",
        "file",
        "file_operations",
        "vm_area_struct",
        "vm_operations_struct",
        "vm_fault",
        "cpuinfo_x86",
        "cpuinfo_topology",
        "page",
    }
    di = elf.get_dwarf_info()
    for cu in di.iter_CUs():
        top = cu.get_top_DIE()
        cname = top.attributes.get("DW_AT_name")
        prod = top.attributes.get("DW_AT_producer")
        cu_name = cname.value.decode("utf-8", "replace") if cname else ""
        cu_prod = prod.value.decode("utf-8", "replace") if prod else ""
        meta["comp_units"].append({"name": cu_name, "producer": cu_prod})

        # Map DIE offset -> (name, decl_line) for abstract_origin lookup
        origin_names: Dict[int, str] = {}
        origin_lines: Dict[int, int] = {}
        for die in cu.iter_DIEs():
            na = die.attributes.get("DW_AT_name")
            ln = die.attributes.get("DW_AT_decl_line")
            if na and isinstance(na.value, bytes):
                origin_names[die.offset] = na.value.decode("utf-8", "replace")
            if ln and isinstance(ln.value, int):
                origin_lines[die.offset] = ln.value

        for die in cu.iter_DIEs():
            if die.tag == "DW_TAG_subprogram":
                na = die.attributes.get("DW_AT_name")
                lo = die.attributes.get("DW_AT_low_pc")
                ln = die.attributes.get("DW_AT_decl_line")
                ao = die.attributes.get("DW_AT_abstract_origin")
                fname = na.value.decode("utf-8", "replace") if (na and isinstance(na.value, bytes)) else ""
                dline = ln.value if (ln and isinstance(ln.value, int)) else None
                if ao:
                    aoff = ao.value + cu.cu_offset if ao.form != "DW_FORM_ref_addr" else ao.value
                    if not fname:
                        fname = origin_names.get(aoff, "")
                    if dline is None:
                        dline = origin_lines.get(aoff)
                if fname and lo:
                    meta["subprograms"][fname] = {
                        "low_pc": lo.value,
                        "decl_line": dline,
                    }
                    inls = set()
                    stack = list(die.iter_children())
                    while stack:
                        cur = stack.pop()
                        if cur.tag == "DW_TAG_inlined_subroutine":
                            ao = cur.attributes.get("DW_AT_abstract_origin")
                            if ao:
                                off = ao.value + cu.cu_offset if ao.form != "DW_FORM_ref_addr" else ao.value
                                if off in origin_names:
                                    inls.add(origin_names[off])
                        stack.extend(cur.iter_children())
                    if inls:
                        meta["inlined_map"][fname] = sorted(inls)
            elif die.tag == "DW_TAG_structure_type":
                na = die.attributes.get("DW_AT_name")
                sname = na.value.decode("utf-8", "replace") if na and isinstance(na.value, bytes) else ""
                if sname in wanted_structs and sname not in meta["structs"]:
                    bs = die.attributes.get("DW_AT_byte_size")
                    members: Dict[str, int] = {}
                    for ch in die.iter_children():
                        if ch.tag != "DW_TAG_member":
                            continue
                        mn = ch.attributes.get("DW_AT_name")
                        ml = ch.attributes.get("DW_AT_data_member_location")
                        if mn and ml and isinstance(ml.value, int):
                            members[mn.value.decode("utf-8", "replace")] = ml.value
                    if members:
                        meta["structs"][sname] = {
                            "byte_size": bs.value if bs else None,
                            "members": members,
                        }
    return meta


def _resolve_target_func(
    reloc: Dict[str, Any],
    func_addr_map: Dict[Tuple[str, int], str],
    elf: "ELFFile",
) -> str:
    sym = reloc["symbol"]
    shndx = reloc["sym_shndx"]
    if isinstance(shndx, int):
        sname = elf.get_section(shndx).name
        target_off = reloc["sym_val"] + reloc["addend"]
        if (sname, target_off) in func_addr_map:
            return func_addr_map[(sname, target_off)]
    return sym


def analyze_ko_bytes(
    data: bytes,
    name: str,
    fops_layout_override: Optional[Dict[str, int]] = None,
    vm_ops_layout_override: Optional[Dict[str, int]] = None,
) -> Dict[str, Any]:
    """Static ELF + DWARF + Capstone analysis of a single x86_64 ET_REL .ko."""
    if not HAVE_ELFTOOLS or not HAVE_CAPSTONE:
        raise RuntimeError("pyelftools and capstone are required for analyze_ko_bytes")

    sha256 = hashlib.sha256(data).hexdigest()
    elf = ELFFile(io.BytesIO(data))
    if elf["e_type"] != "ET_REL" or elf["e_machine"] != "EM_X86_64" or not elf.little_endian:
        raise ValueError(f"{name}: expected little-endian x86_64 ET_REL")

    symtab = elf.get_section_by_name(".symtab")
    if symtab is None:
        raise ValueError(f"{name}: missing .symtab")

    relocs_by_sec = _collect_relocs(elf)
    dwarf = _extract_dwarf_metadata(elf)

    # .modinfo
    modinfo_sec = elf.get_section_by_name(".modinfo")
    modinfo_raw: List[str] = []
    modinfo_kv: Dict[str, str] = {}
    if modinfo_sec:
        for item in modinfo_sec.data().split(b"\x00"):
            if not item:
                continue
            s = item.decode("utf-8", "replace")
            modinfo_raw.append(s)
            if "=" in s:
                k, v = s.split("=", 1)
                modinfo_kv[k] = v

    # __versions
    versions: List[Dict[str, str]] = []
    ver_sec = elf.get_section_by_name("__versions")
    if ver_sec:
        vdata = ver_sec.data()
        for off in range(0, len(vdata), 64):
            chunk = vdata[off:off + 64]
            if len(chunk) < 64:
                break
            crc = struct.unpack_from("<Q", chunk, 0)[0]
            sym_name = chunk[8:].split(b"\x00", 1)[0].decode("utf-8", "replace")
            if sym_name:
                versions.append({"symbol": sym_name, "crc": f"0x{crc:08x}"})

    # Special kernel sections
    sec_names = {s.name: s["sh_size"] for s in elf.iter_sections()}
    ksymtab_sections = sorted(n for n in sec_names if n.startswith("__ksymtab"))
    extable_sections = sorted(n for n in sec_names if "ex_table" in n or "extable" in n)

    # Symbols classification
    raw_funcs: List[Dict[str, Any]] = []
    objects: List[Dict[str, Any]] = []
    undef_syms: List[str] = []
    for sym in symtab.iter_symbols():
        st_type = sym["st_info"]["type"]
        st_bind = sym["st_info"]["bind"]
        shndx = sym["st_shndx"]
        if shndx == "SHN_UNDEF" and sym.name:
            undef_syms.append(sym.name)
        elif st_type == "STT_FUNC" and isinstance(shndx, int) and sym["st_size"] > 0:
            raw_funcs.append({
                "name": sym.name,
                "bind": st_bind,
                "shndx": shndx,
                "section": elf.get_section(shndx).name,
                "offset": sym["st_value"],
                "size": sym["st_size"],
            })
        elif st_type == "STT_OBJECT" and isinstance(shndx, int) and sym.name:
            objects.append({
                "name": sym.name,
                "bind": st_bind,
                "shndx": shndx,
                "section": elf.get_section(shndx).name,
                "offset": sym["st_value"],
                "size": sym["st_size"],
            })

    # Group aliased functions (e.g. myinit/init_module, myexit/cleanup_module)
    grouped: Dict[Tuple[int, int, int], List[Dict[str, Any]]] = {}
    for f in raw_funcs:
        grouped.setdefault((f["shndx"], f["offset"], f["size"]), []).append(f)

    func_addr_map: Dict[Tuple[str, int], str] = {}
    for (shndx, start, _size), grp in grouped.items():
        sname = elf.get_section(shndx).name
        # Prefer descriptive name over init_module/cleanup_module when both exist
        names = sorted(g["name"] for g in grp)
        primary = next((n for n in names if not n.endswith("_module")), names[0])
        func_addr_map[(sname, start)] = primary

    # Inspect fops and vm_ops
    fops_offsets = (
        fops_layout_override
        or dwarf["structs"].get("file_operations", {}).get("members")
        or {}
    )
    vm_ops_offsets = (
        vm_ops_layout_override
        or dwarf["structs"].get("vm_operations_struct", {}).get("members")
        or {}
    )

    def inspect_ops_table(obj_name: str, layout: Dict[str, int]) -> Dict[str, Any]:
        matches = [o for o in objects if o["name"] == obj_name]
        if not matches:
            return {"present": False, "slots": {}, "populated": []}
        o = matches[0]
        sec = elf.get_section(o["shndx"])
        raw = sec.data()[o["offset"]:o["offset"] + o["size"]]
        srels = [
            r for r in relocs_by_sec.get(o["shndx"], [])
            if o["offset"] <= r["offset"] < o["offset"] + o["size"]
        ]
        slots: Dict[str, Any] = {}
        populated: List[str] = []
        for field, foff in sorted(layout.items(), key=lambda kv: kv[1]):
            if foff + 8 > o["size"]:
                continue
            frels = [r for r in srels if r["offset"] - o["offset"] == foff]
            raw_qword = struct.unpack_from("<Q", raw, foff)[0]
            if frels:
                tgt = _resolve_target_func(frels[0], func_addr_map, elf)
                slots[field] = {
                    "offset": foff,
                    "target": tgt,
                    "reloc_type": frels[0]["type"],
                    "null": False,
                }
                populated.append(field)
            else:
                slots[field] = {
                    "offset": foff,
                    "target": None,
                    "raw_qword": raw_qword,
                    "null": raw_qword == 0,
                }
                if raw_qword != 0:
                    populated.append(field)
        return {
            "present": True,
            "section": o["section"],
            "offset": o["offset"],
            "size": o["size"],
            "populated": populated,
            "slots": slots,
        }

    fops_info = inspect_ops_table("fops", fops_offsets)
    vm_ops_info = inspect_ops_table("vm_ops", vm_ops_offsets)

    # .smp_locks audit
    smp_locks: List[Dict[str, Any]] = []
    smp_sec = elf.get_section_by_name(".smp_locks")
    if smp_sec:
        smp_idx = next(
            i for i, s in enumerate(elf.iter_sections()) if s.name == ".smp_locks"
        )
        for r in relocs_by_sec.get(smp_idx, []):
            smp_locks.append({
                "symbol": r["symbol"],
                "addend": r["addend"],
            })

    # Disassemble EVERY function
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    functions: List[Dict[str, Any]] = []
    pfx_stubs: List[Dict[str, Any]] = []
    incomplete_decodes: List[str] = []
    all_hw_insns: List[Dict[str, Any]] = []
    all_loops: List[Dict[str, Any]] = []
    findings: Dict[str, Any] = {
        "raw_msr_sites": [],
        "amd_special_0xc0011012_sites": [],
        "mem_read64_split_readl": False,
        "mem_read32_done_before_result": False,
        "wait_ec_clobber_loops": [],
        "rdpci_missing_in_cfc": False,
        "pci_off_by_one_0xdfffffff_funcs": [],
        "pci_decimal_ecam_funcs": [],
        "unconditional_ioremap_probes": [],
        "cpuid_uninitialized_subleaf_funcs": [],
        "smbus_imports": [],
        "lock_imports": [],
        "delay_imports": [],
        "capability_imports": [],
        "acpi_ec_imports": [],
        "pci_core_imports": [],
        "msr_safe_imports": [],
    }

    # Classify imported symbols
    all_imports = sorted(set(undef_syms) | {v["symbol"] for v in versions})
    for sym in all_imports:
        if any(sym.startswith(p) for p in LOCK_SYMBOL_PREFIXES):
            findings["lock_imports"].append(sym)
        if sym in DELAY_SYMBOL_NAMES:
            findings["delay_imports"].append(sym)
        if any(sym.startswith(p) for p in SMBUS_SYMBOL_PREFIXES):
            findings["smbus_imports"].append(sym)
        if sym in CAP_SYMBOL_NAMES:
            findings["capability_imports"].append(sym)
        if sym in ACPI_EC_SYMBOL_NAMES:
            findings["acpi_ec_imports"].append(sym)
        if any(sym.startswith(p) for p in PCI_CORE_PREFIXES):
            findings["pci_core_imports"].append(sym)
        if sym in MSR_SAFE_NAMES:
            findings["msr_safe_imports"].append(sym)

    for (shndx, start, size), grp in sorted(
        grouped.items(), key=lambda kv: (elf.get_section(kv[0][0]).name, kv[0][1])
    ):
        sec = elf.get_section(shndx)
        code = sec.data()[start:start + size]
        names = sorted(g["name"] for g in grp)
        primary = next((n for n in names if not n.endswith("_module")), names[0])
        binds = sorted({g["bind"] for g in grp})
        if primary.startswith("__pfx_"):
            all_nop = all(b == 0x90 for b in code)
            pfx_stubs.append({
                "name": primary,
                "aliases": names,
                "section": sec.name,
                "offset": start,
                "size": size,
                "all_nop": all_nop,
            })
            continue

        sec_relocs = relocs_by_sec.get(shndx, [])
        frels = [r for r in sec_relocs if start <= r["offset"] < start + size]
        insns = list(cs.disasm(code, start))
        decoded = sum(i.size for i in insns)
        if decoded != size:
            incomplete_decodes.append(primary)

        hw_ops: List[Dict[str, Any]] = []
        calls: List[str] = []
        strings: List[str] = []
        loops: List[Dict[str, Any]] = []
        imms_text: List[str] = []
        insn_seq: List[Tuple[int, str, str, List[Dict[str, Any]]]] = []

        for ins in insns:
            irels = [r for r in frels if ins.address <= r["offset"] < ins.address + ins.size]
            insn_seq.append((ins.address, ins.mnemonic, ins.op_str, irels))
            imms_text.append(f"{ins.mnemonic} {ins.op_str}")
            for r in irels:
                if r["string"]:
                    strings.append(r["string"])
                if ins.mnemonic in ("call", "jmp"):
                    calls.append(r["symbol"])
            mn = ins.mnemonic
            if (
                mn in (
                    "rdmsr", "wrmsr", "cpuid", "rdtsc", "rdtscp",
                    "in", "out", "insb", "insw", "insd", "outsb", "outsw", "outsd",
                    "cli", "sti", "mfence", "sfence", "lfence", "ud2", "pause",
                    "xchg", "cmpxchg",
                )
                or mn.startswith("lock ")
            ):
                rec = {
                    "func": primary,
                    "offset": f"0x{ins.address:x}",
                    "mnemonic": mn,
                    "operands": ins.op_str,
                }
                hw_ops.append(rec)
                all_hw_insns.append(rec)
                if mn in ("rdmsr", "wrmsr"):
                    findings["raw_msr_sites"].append(rec)

            # Backward conditional branch = true loop (exclude shared-epilogue
            # jumps where a return/return_thunk sits between tgt and ins.address)
            if mn.startswith("j") and mn != "jmp" and ins.op_str.startswith("0x"):
                try:
                    tgt = int(ins.op_str, 16)
                except ValueError:
                    tgt = -1
                if start <= tgt <= ins.address:
                    loop_body = [
                        (a, m, o, ir) for (a, m, o, ir) in insn_seq if tgt <= a <= ins.address
                    ]
                    has_return_inside = any(
                        m == "ret"
                        or (m == "jmp" and any(r["symbol"] == "__x86_return_thunk" for r in ir))
                        for _, m, _, ir in loop_body
                    )
                    if has_return_inside:
                        continue
                    has_in = any(m == "in" for _, m, _, _ in loop_body)
                    clobbers_eax = (
                        has_in
                        and any(m == "xor" and o in ("rax, rax", "eax, eax") for _, m, o, _ in loop_body)
                        and any(m == "sub" and o.startswith("eax, 1") for _, m, o, _ in loop_body)
                    )
                    lrec = {
                        "func": primary,
                        "loop_start": f"0x{tgt:x}",
                        "branch_at": f"0x{ins.address:x}",
                        "branch_mnemonic": mn,
                        "insn_count": len(loop_body),
                        "has_port_in": has_in,
                        "clobbers_eax_counter": clobbers_eax,
                    }
                    loops.append(lrec)
                    all_loops.append(lrec)
                    if clobbers_eax:
                        findings["wait_ec_clobber_loops"].append(lrec)

        joined = "\n".join(imms_text)

        # Pattern 1: AMD special MSR 0xC0011012
        if "0xc0011012" in joined and any(h["mnemonic"] == "rdmsr" for h in hw_ops):
            findings["amd_special_0xc0011012_sites"].append(primary)

        # Pattern 2: mem_read64 split 2x readl
        if primary == "mem_read64":
            has_dw0 = any(m == "mov" and "dword ptr [" in o and "+ 4]" not in o for _, m, o, _ in insn_seq)
            has_dw4 = any(m == "mov" and "dword ptr [" in o and "+ 4]" in o for _, m, o, _ in insn_seq)
            has_shl32 = any(m == "shl" and ", 0x20" in o for _, m, o, _ in insn_seq)
            if has_dw0 and has_dw4 and has_shl32:
                findings["mem_read64_split_readl"] = True

        # Pattern 3: mem_read32 done-before-result store order
        if primary == "mem_read32":
            done_idx = None
            res_idx = None
            for idx, (_, m, o, _) in enumerate(insn_seq):
                if m == "mov" and re.match(r"qword ptr \[r\w+\], 1$", o):
                    done_idx = idx
                if m == "mov" and re.match(r"qword ptr \[r\w+ \+ 8\], r\w+$", o):
                    res_idx = idx
            if done_idx is not None and res_idx is not None and done_idx < res_idx:
                findings["mem_read32_done_before_result"] = True

        # Pattern 4: rdpci missing `in eax, dx` before `cmp ax, 0x8086`
        if "cmp ax, 0x8086" in joined:
            cmp_idx = next(i for i, (_, m, o, _) in enumerate(insn_seq) if m == "cmp" and o == "ax, 0x8086")
            prev_window = insn_seq[max(0, cmp_idx - 12):cmp_idx]
            has_out_cf8 = any(m == "out" for _, m, _, _ in prev_window)
            has_in_cfc = any(m == "in" for _, m, _, _ in prev_window)
            if has_out_cf8 and not has_in_cfc:
                findings["rdpci_missing_in_cfc"] = True

        # Pattern 5: 0xe0000000 followed by dec esi (0xdfffffff off-by-one)
        for i in range(len(insn_seq) - 1):
            _, m0, o0, _ = insn_seq[i]
            _, m1, o1, _ = insn_seq[i + 1]
            if m0 == "mov" and "0xe0000000" in o0 and m1 == "dec" and o1 == "esi":
                findings["pci_off_by_one_0xdfffffff_funcs"].append(primary)

        # Pattern 6: Decimal ECAM multipliers 0xf4240 / 0x7d00 / 0xfa0
        if "0xf4240" in joined and "0x7d00" in joined and "0xfa0" in joined:
            findings["pci_decimal_ecam_funcs"].append(primary)

        # Pattern 7: Unconditional ioremap without iounmap
        if "ioremap" in calls and "iounmap" not in calls:
            probe_addrs = []
            for idx, (_, m, o, irels) in enumerate(insn_seq):
                if m == "call" and any(r["symbol"] == "ioremap" for r in irels):
                    win = insn_seq[max(0, idx - 12):idx]
                    for _, wm, wo, _ in reversed(win):
                        if wm == "mov" and wo.startswith("edi, 0x"):
                            probe_addrs.append(wo.split(", ", 1)[1])
                            break
            findings["unconditional_ioremap_probes"].append({
                "func": primary,
                "phys_addrs": probe_addrs,
            })

        # Pattern 8: CPUID without initializing ECX/RCX
        if any(h["mnemonic"] == "cpuid" for h in hw_ops):
            cpuid_idx = next(i for i, (_, m, _, _) in enumerate(insn_seq) if m == "cpuid")
            pre = insn_seq[:cpuid_idx]
            sets_ecx = any(
                (m in ("mov", "xor", "movzx", "movabs"))
                and (o.startswith("ecx,") or o.startswith("rcx,"))
                for _, m, o, _ in pre
            )
            if not sets_ecx:
                findings["cpuid_uninitialized_subleaf_funcs"].append(primary)

        functions.append({
            "name": primary,
            "aliases": names,
            "binds": binds,
            "section": sec.name,
            "offset": start,
            "size": size,
            "insn_count": len(insns),
            "decoded_complete": decoded == size,
            "code_sha256_16": hashlib.sha256(code).hexdigest()[:16],
            "decl_line": dwarf["subprograms"].get(primary, {}).get("decl_line"),
            "inlined": dwarf["inlined_map"].get(primary, []),
            "hw_ops": hw_ops,
            "calls": sorted(set(calls)),
            "strings": sorted(set(strings)),
            "loops": loops,
        })

    return {
        "file": name,
        "bytes": len(data),
        "sha256": sha256,
        "modinfo": modinfo_kv,
        "modinfo_raw": modinfo_raw,
        "section_count": len(sec_names),
        "ksymtab_sections": ksymtab_sections,
        "extable_sections": extable_sections,
        "smp_locks": smp_locks,
        "has_jump_table": "__jump_table" in sec_names,
        "has_version_ext": "__version_ext_names" in sec_names and "__version_ext_crcs" in sec_names,
        "versions_count": len(versions),
        "versions": versions,
        "undef_symbols": sorted(set(undef_syms)),
        "objects": sorted(objects, key=lambda x: (x["section"], x["offset"], x["name"])),
        "fops": fops_info,
        "vm_ops": vm_ops_info,
        "dwarf_structs": dwarf["structs"],
        "dwarf_comp_units": dwarf["comp_units"],
        "function_count": len(functions),
        "pfx_stub_count": len(pfx_stubs),
        "pfx_all_nop": all(p["all_nop"] for p in pfx_stubs),
        "incomplete_decodes": incomplete_decodes,
        "functions": functions,
        "all_hw_insns": all_hw_insns,
        "all_loops": all_loops,
        "findings": findings,
    }


# ---------------------------------------------------------------------------
# Stage 3: Unicorn x86_64 ET_REL Relocating Emulator & Dynamic Proofs
# ---------------------------------------------------------------------------

class KoUnicornHarness:
    """Relocates an x86_64 ET_REL .ko into Unicorn virtual memory and executes
    real driver functions against deterministic kernel API mocks."""

    IMAGE_BASE = 0x10000000
    STUB_BASE = 0x18000000
    EXT_DATA_BASE = 0x19000000
    STACK_BASE = 0x20000000
    STACK_SIZE = 0x00100000
    HEAP_BASE = 0x30000000
    HEAP_SIZE = 0x00200000
    MMIO_BASE = 0x40000000
    MMIO_SIZE = 0x00100000
    PERCPU_BASE = 0x50000000
    PERCPU_SIZE = 0x00100000
    SENTINEL_RET = 0x1F000000

    def __init__(self, data: bytes) -> None:
        if not (HAVE_ELFTOOLS and HAVE_UNICORN):
            raise RuntimeError("pyelftools and unicorn are required for KoUnicornHarness")
        self.elf = ELFFile(io.BytesIO(data))
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)

        self.sec_addrs: Dict[int, int] = {}
        self.sec_sizes: Dict[int, int] = {}
        self.sym_addrs: Dict[str, int] = {}
        self.stub_addr_to_name: Dict[int, str] = {}
        self.func_addr_to_name: Dict[int, str] = {}

        # Runtime mock state
        self.heap_cursor = self.HEAP_BASE
        self.events: List[Dict[str, Any]] = []
        self.io_events: List[Tuple[str, int, int, int]] = []
        self.msr_events: List[Dict[str, Any]] = []
        self.cpuid_events: List[Dict[str, Any]] = []
        self.rdtsc_events: List[Dict[str, Any]] = []
        self.mem_watches: Dict[str, Tuple[int, int]] = {}
        self.mem_write_log: List[Tuple[str, int, int, int]] = []
        self.mem_read_log: List[Tuple[str, int, int]] = []

        # Programmable mock responses
        self.kthread_return_override: Optional[int] = None
        self.alloc_chrdev_rc = 0
        self.ioremap_return_null = False
        self.in_port_handler = self._default_in_port
        self.msr_read_value = (0xCAFE1234, 0xBEEF5678)
        self.cpuid_return = (0x000B0671, 0x01200800, 0x7FFAFBFF, 0xBFEBFBFF)
        self.rdtsc_return = (0x89ABCDEF, 0x01234567)
        self.step_limit = 50000
        self.step_count = 0
        self.hit_step_limit = False
        self._resume_rip: Optional[int] = None

        self._load_and_relocate()
        self._install_hooks()

    def _default_in_port(self, port: int, size: int) -> int:
        return 0

    def _alloc(self, size: int, align: int = 16) -> int:
        self.heap_cursor = _align_up(self.heap_cursor, align)
        addr = self.heap_cursor
        self.heap_cursor += _align_up(size, align)
        self.uc.mem_write(addr, b"\x00" * size)
        return addr

    def _load_and_relocate(self) -> None:
        load_names = {
            ".text",
            ".init.text",
            ".exit.text",
            ".rodata",
            ".rodata.str1.1",
            ".rodata.str1.8",
            ".data",
            ".bss",
        }
        cursor = self.IMAGE_BASE
        for idx, sec in enumerate(self.elf.iter_sections()):
            if sec.name not in load_names:
                continue
            sz = max(sec["sh_size"], 1)
            map_sz = _align_up(sz, 0x1000)
            self.sec_addrs[idx] = cursor
            self.sec_sizes[idx] = sec["sh_size"]
            self.uc.mem_map(cursor, map_sz, UC_PROT_ALL)
            if sec["sh_type"] != "SHT_NOBITS":
                self.uc.mem_write(cursor, sec.data())
            cursor += map_sz

        # Auxiliary regions
        self.uc.mem_map(self.STUB_BASE, 0x10000, UC_PROT_ALL)
        self.uc.mem_write(self.STUB_BASE, b"\xc3" * 0x10000)
        self.uc.mem_map(self.EXT_DATA_BASE, 0x20000, UC_PROT_ALL)
        self.uc.mem_map(self.STACK_BASE, self.STACK_SIZE, UC_PROT_ALL)
        self.uc.mem_map(self.HEAP_BASE, self.HEAP_SIZE, UC_PROT_ALL)
        self.uc.mem_map(self.MMIO_BASE, self.MMIO_SIZE, UC_PROT_ALL)
        self.uc.mem_map(self.PERCPU_BASE, self.PERCPU_SIZE, UC_PROT_ALL)
        self.uc.mem_map(self.SENTINEL_RET, 0x1000, UC_PROT_ALL)
        self.uc.mem_write(self.SENTINEL_RET, b"\x90" * 0x1000)

        # Build symbol address table
        symtab = self.elf.get_section_by_name(".symtab")
        ext_data_names = {
            "__ref_stack_chk_guard",
            "__num_online_cpus",
            "cpu_info",
            "__per_cpu_offset",
            "kmalloc_caches",
            "random_kmalloc_seed",
            "page_offset_base",
            "vmemmap_base",
            "phys_base",
            "hugetlb_optimize_vmemmap_key",
            "validate_usercopy_range",
        }
        stub_cur = self.STUB_BASE
        ext_cur = self.EXT_DATA_BASE

        for i, sym in enumerate(symtab.iter_symbols()):
            shndx = sym["st_shndx"]
            sname = sym.name
            if isinstance(shndx, int) and shndx in self.sec_addrs:
                addr = self.sec_addrs[shndx] + sym["st_value"]
                if sname:
                    self.sym_addrs[sname] = addr
                    if sym["st_info"]["type"] == "STT_FUNC" and not sname.startswith("__pfx_"):
                        self.func_addr_to_name[addr] = sname
            elif shndx == "SHN_UNDEF" and sname:
                if sname in self.sym_addrs:
                    continue
                if sname in ext_data_names:
                    self.sym_addrs[sname] = ext_cur
                    ext_cur += 0x2000
                else:
                    self.sym_addrs[sname] = stub_cur
                    self.stub_addr_to_name[stub_cur] = sname
                    stub_cur += 16

        # Apply relocations on all loaded sections
        for sec in self.elf.iter_sections():
            if not isinstance(sec, RelocationSection):
                continue
            tgt_idx = sec["sh_info"]
            if tgt_idx not in self.sec_addrs:
                continue
            tgt_base = self.sec_addrs[tgt_idx]
            link_symtab = self.elf.get_section(sec["sh_link"])
            for rel in sec.iter_relocations():
                sym = link_symtab.get_symbol(rel["r_info_sym"])
                shndx = sym["st_shndx"]
                if isinstance(shndx, int) and shndx in self.sec_addrs:
                    s_val = self.sec_addrs[shndx] + sym["st_value"]
                elif sym.name in self.sym_addrs:
                    s_val = self.sym_addrs[sym.name]
                else:
                    continue
                p_val = tgt_base + rel["r_offset"]
                a_val = rel["r_addend"] if rel.is_RELA() else 0
                rtype = rel["r_info_type"]
                if rtype == R_X86_64_64:
                    self.uc.mem_write(p_val, struct.pack("<Q", (s_val + a_val) & 0xFFFFFFFFFFFFFFFF))
                elif rtype in (R_X86_64_PC32, R_X86_64_PLT32):
                    disp = (s_val + a_val) - p_val
                    self.uc.mem_write(p_val, struct.pack("<i", disp))
                elif rtype == R_X86_64_32S:
                    self.uc.mem_write(p_val, struct.pack("<i", s_val + a_val))
                elif rtype == R_X86_64_32:
                    self.uc.mem_write(p_val, struct.pack("<I", (s_val + a_val) & 0xFFFFFFFF))

        # Seed stack canary & kernel globals
        if "__ref_stack_chk_guard" in self.sym_addrs:
            self.uc.mem_write(self.sym_addrs["__ref_stack_chk_guard"], struct.pack("<Q", 0x5A5A1234DEADBEEF))
        if "page_offset_base" in self.sym_addrs:
            self.uc.mem_write(self.sym_addrs["page_offset_base"], struct.pack("<Q", 0x0))
        if "phys_base" in self.sym_addrs:
            self.uc.mem_write(self.sym_addrs["phys_base"], struct.pack("<Q", 0x0))
        if "vmemmap_base" in self.sym_addrs:
            self.uc.mem_write(self.sym_addrs["vmemmap_base"], struct.pack("<Q", self.PERCPU_BASE + 0x8000))
        self.uc.reg_write(UC_X86_REG_GS_BASE, 0)

    def _read_cstr_mem(self, addr: int) -> str:
        if addr == 0:
            return ""
        raw = bytes(self.uc.mem_read(addr, 64))
        return _read_cstr_from_buf(raw, 0)

    def _handle_stub(self, name: str) -> None:
        rdi = self.uc.reg_read(UC_X86_REG_RDI)
        rsi = self.uc.reg_read(UC_X86_REG_RSI)
        rdx = self.uc.reg_read(UC_X86_REG_RDX)
        rcx = self.uc.reg_read(UC_X86_REG_RCX)
        r8 = self.uc.reg_read(UC_X86_REG_R8)

        if name in ("__fentry__", "__x86_return_thunk"):
            return

        if name == "ioremap":
            self.events.append({"api": "ioremap", "phys": rdi, "size": rsi})
            if self.ioremap_return_null:
                self.uc.reg_write(UC_X86_REG_RAX, 0)
            else:
                self.uc.reg_write(UC_X86_REG_RAX, self.MMIO_BASE)
        elif name == "iounmap":
            self.events.append({"api": "iounmap", "addr": rdi})
            self.uc.reg_write(UC_X86_REG_RAX, 0)
        elif name == "kthread_create_on_node":
            worker = self.func_addr_to_name.get(rdi, f"0x{rdi:x}")
            tname = self._read_cstr_mem(rcx)
            self.events.append({
                "api": "kthread_create_on_node",
                "worker": worker,
                "data": rsi,
                "node": rdx & 0xFFFFFFFF,
                "name": tname,
            })
            ret = self.kthread_return_override if self.kthread_return_override is not None else 0x33330000
            self.uc.reg_write(UC_X86_REG_RAX, ret & 0xFFFFFFFFFFFFFFFF)
        elif name == "kthread_create_on_cpu":
            worker = self.func_addr_to_name.get(rdi, f"0x{rdi:x}")
            tname = self._read_cstr_mem(rcx)
            self.events.append({
                "api": "kthread_create_on_cpu",
                "worker": worker,
                "data": rsi,
                "cpu": rdx & 0xFFFFFFFF,
                "name": tname,
            })
            ret = self.kthread_return_override if self.kthread_return_override is not None else 0x33331000
            self.uc.reg_write(UC_X86_REG_RAX, ret & 0xFFFFFFFFFFFFFFFF)
        elif name == "wake_up_process":
            self.events.append({"api": "wake_up_process", "task": rdi})
            self.uc.reg_write(UC_X86_REG_RAX, 1)
        elif name == "_printk":
            fmt = self._read_cstr_mem(rdi)
            self.events.append({"api": "_printk", "fmt": fmt, "arg1": rsi})
            self.uc.reg_write(UC_X86_REG_RAX, 0)
        elif name == "__kmalloc_cache_noprof":
            ptr = self._alloc(max(rdx, 16))
            self.events.append({"api": "__kmalloc_cache_noprof", "size": rdx, "ret": ptr})
            self.uc.reg_write(UC_X86_REG_RAX, ptr)
        elif name == "get_zeroed_page_noprof":
            ptr = self._alloc(0x1000, 0x1000)
            self.events.append({"api": "get_zeroed_page_noprof", "ret": ptr})
            self.uc.reg_write(UC_X86_REG_RAX, ptr)
        elif name == "free_pages":
            self.events.append({"api": "free_pages", "addr": rdi, "order": rsi})
            self.uc.reg_write(UC_X86_REG_RAX, 0)
        elif name == "kfree":
            self.events.append({"api": "kfree", "addr": rdi})
            self.uc.reg_write(UC_X86_REG_RAX, 0)
        elif name == "_copy_to_user":
            blob = bytes(self.uc.mem_read(rsi, min(rdx, 0x1000)))
            self.uc.mem_write(rdi, blob)
            self.events.append({"api": "_copy_to_user", "to": rdi, "from": rsi, "len": rdx})
            self.uc.reg_write(UC_X86_REG_RAX, 0)
        elif name == "_copy_from_user":
            blob = bytes(self.uc.mem_read(rsi, min(rdx, 0x1000)))
            self.uc.mem_write(rdi, blob)
            self.events.append({"api": "_copy_from_user", "to": rdi, "from": rsi, "len": rdx})
            self.uc.reg_write(UC_X86_REG_RAX, 0)
        elif name == "__copy_overflow":
            self.events.append({"api": "__copy_overflow", "size": rdi, "count": rsi})
            self.uc.reg_write(UC_X86_REG_RAX, 0)
        elif name == "__check_object_size":
            self.events.append({"api": "__check_object_size", "ptr": rdi, "len": rsi, "to_user": rdx})
            self.uc.reg_write(UC_X86_REG_RAX, 0)
        elif name == "alloc_chrdev_region":
            self.events.append({"api": "alloc_chrdev_region", "name": self._read_cstr_mem(rcx)})
            if self.alloc_chrdev_rc == 0:
                self.uc.mem_write(rdi, struct.pack("<I", 0x0F100000))
            self.uc.reg_write(UC_X86_REG_RAX, self.alloc_chrdev_rc & 0xFFFFFFFFFFFFFFFF)
        elif name == "class_create":
            self.events.append({"api": "class_create", "name": self._read_cstr_mem(rdi)})
            self.uc.reg_write(UC_X86_REG_RAX, 0x33332000)
        elif name == "device_create":
            self.events.append({"api": "device_create", "name": self._read_cstr_mem(r8)})
            self.uc.reg_write(UC_X86_REG_RAX, 0x33333000)
        elif name in ("cdev_init", "cdev_add", "device_destroy", "cdev_del", "class_destroy", "unregister_chrdev_region"):
            self.events.append({"api": name, "arg0": rdi, "arg1": rsi})
            self.uc.reg_write(UC_X86_REG_RAX, 0)
        elif name == "__ubsan_handle_out_of_bounds":
            self.events.append({"api": "__ubsan_handle_out_of_bounds", "index": rsi})
            self.uc.reg_write(UC_X86_REG_RAX, 0)
        else:
            self.events.append({"api": name, "arg0": rdi, "arg1": rsi})
            self.uc.reg_write(UC_X86_REG_RAX, 0)

    def _install_hooks(self) -> None:
        def hook_in(u: "Uc", port: int, size: int, _: Any) -> int:
            val = self.in_port_handler(port, size)
            self.io_events.append(("in", port, size, val))
            return val

        def hook_out(u: "Uc", port: int, size: int, val: int, _: Any) -> None:
            self.io_events.append(("out", port, size, val))

        def hook_cpuid(u: "Uc", _: Any) -> bool:
            eax = u.reg_read(UC_X86_REG_RAX) & 0xFFFFFFFF
            ecx = u.reg_read(UC_X86_REG_RCX) & 0xFFFFFFFF
            self.cpuid_events.append({"eax_in": eax, "ecx_in": ecx})
            a, b, c, d = self.cpuid_return
            u.reg_write(UC_X86_REG_RAX, a)
            u.reg_write(UC_X86_REG_RBX, b)
            u.reg_write(UC_X86_REG_RCX, c)
            u.reg_write(UC_X86_REG_RDX, d)
            return True

        def hook_code(u: "Uc", addr: int, size: int, _: Any) -> None:
            self.step_count += 1
            if self.step_count > self.step_limit:
                self.hit_step_limit = True
                u.emu_stop()
                return
            if addr in self.stub_addr_to_name:
                self._handle_stub(self.stub_addr_to_name[addr])
                return
            if size == 2:
                op = bytes(u.mem_read(addr, 2))
                if op == b"\x0f\x32":  # rdmsr
                    self.msr_events.append({
                        "op": "rdmsr",
                        "rcx": u.reg_read(UC_X86_REG_RCX),
                        "rbx": u.reg_read(UC_X86_REG_RBX),
                        "rsi": u.reg_read(UC_X86_REG_RSI),
                    })
                    lo, hi = self.msr_read_value
                    u.reg_write(UC_X86_REG_RAX, lo & 0xFFFFFFFF)
                    u.reg_write(UC_X86_REG_RDX, hi & 0xFFFFFFFF)
                    self._resume_rip = addr + 2
                    u.emu_stop()
                elif op == b"\x0f\x30":  # wrmsr
                    self.msr_events.append({
                        "op": "wrmsr",
                        "rcx": u.reg_read(UC_X86_REG_RCX),
                        "eax": u.reg_read(UC_X86_REG_RAX) & 0xFFFFFFFF,
                        "edx": u.reg_read(UC_X86_REG_RDX) & 0xFFFFFFFF,
                    })
                    self._resume_rip = addr + 2
                    u.emu_stop()
                elif op == b"\x0f\x31":  # rdtsc
                    lo, hi = self.rdtsc_return
                    self.rdtsc_events.append({"eax": lo, "edx": hi})
                    u.reg_write(UC_X86_REG_RAX, lo & 0xFFFFFFFF)
                    u.reg_write(UC_X86_REG_RDX, hi & 0xFFFFFFFF)
                    self._resume_rip = addr + 2
                    u.emu_stop()

        def hook_mem_write(u: "Uc", access: int, addr: int, size: int, val: int, _: Any) -> None:
            for tag, (base, length) in self.mem_watches.items():
                if base <= addr < base + length:
                    self.mem_write_log.append((tag, addr - base, size, val))

        def hook_mem_read(u: "Uc", access: int, addr: int, size: int, val: int, _: Any) -> None:
            for tag, (base, length) in self.mem_watches.items():
                if base <= addr < base + length:
                    self.mem_read_log.append((tag, addr - base, size))

        self.uc.hook_add(UC_HOOK_INSN, hook_in, None, 1, 0, UC_X86_INS_IN)
        self.uc.hook_add(UC_HOOK_INSN, hook_out, None, 1, 0, UC_X86_INS_OUT)
        self.uc.hook_add(UC_HOOK_INSN, hook_cpuid, None, 1, 0, UC_X86_INS_CPUID)
        self.uc.hook_add(UC_HOOK_CODE, hook_code)
        self.uc.hook_add(UC_HOOK_MEM_WRITE, hook_mem_write)
        self.uc.hook_add(UC_HOOK_MEM_READ, hook_mem_read)

    def reset_logs(self) -> None:
        self.events.clear()
        self.io_events.clear()
        self.msr_events.clear()
        self.cpuid_events.clear()
        self.rdtsc_events.clear()
        self.mem_write_log.clear()
        self.mem_read_log.clear()
        self.step_count = 0
        self.hit_step_limit = False
        self.kthread_return_override = None
        self.ioremap_return_null = False
        self.alloc_chrdev_rc = 0
        self.in_port_handler = self._default_in_port

    def call(
        self,
        func_name: str,
        rdi: int = 0,
        rsi: int = 0,
        rdx: int = 0,
        rcx: int = 0,
        r8: int = 0,
        r9: int = 0,
        step_limit: int = 50000,
    ) -> int:
        addr = self.sym_addrs[func_name]
        rsp = self.STACK_BASE + self.STACK_SIZE - 0x1000
        self.uc.mem_write(rsp, struct.pack("<Q", self.SENTINEL_RET))
        self.uc.reg_write(UC_X86_REG_RSP, rsp)
        self.uc.reg_write(UC_X86_REG_RBP, rsp)
        self.uc.reg_write(UC_X86_REG_RDI, rdi & 0xFFFFFFFFFFFFFFFF)
        self.uc.reg_write(UC_X86_REG_RSI, rsi & 0xFFFFFFFFFFFFFFFF)
        self.uc.reg_write(UC_X86_REG_RDX, rdx & 0xFFFFFFFFFFFFFFFF)
        self.uc.reg_write(UC_X86_REG_RCX, rcx & 0xFFFFFFFFFFFFFFFF)
        self.uc.reg_write(UC_X86_REG_R8, r8 & 0xFFFFFFFFFFFFFFFF)
        self.uc.reg_write(UC_X86_REG_R9, r9 & 0xFFFFFFFFFFFFFFFF)
        self.uc.reg_write(UC_X86_REG_RAX, 0)
        self.step_count = 0
        self.hit_step_limit = False
        self.step_limit = step_limit

        rip = addr
        while rip != self.SENTINEL_RET and not self.hit_step_limit:
            self._resume_rip = None
            self.uc.emu_start(rip, self.SENTINEL_RET)
            if self._resume_rip is not None:
                rip = self._resume_rip
            else:
                rip = self.uc.reg_read(UC_X86_REG_RIP)
                break
        return self.uc.reg_read(UC_X86_REG_RAX)

    def setup_slot(self, uid: int, req_words: Sequence[int]) -> Tuple[int, int]:
        req_ptr = self._alloc(96, 16)
        mbox_ptr = self._alloc(0x1000, 0x1000)
        padded = list(req_words) + [0] * (12 - len(req_words))
        self.uc.mem_write(req_ptr, struct.pack("<12Q", *padded[:12]))
        self.uc.mem_write(self.sym_addrs["user_request"] + uid * 8, struct.pack("<Q", req_ptr))
        self.uc.mem_write(self.sym_addrs["p_data_addr"] + uid * 8, struct.pack("<Q", mbox_ptr))
        return req_ptr, mbox_ptr

    def read_mbox(self, mbox_ptr: int, count: int = 5) -> List[int]:
        return list(struct.unpack(f"<{count}Q", bytes(self.uc.mem_read(mbox_ptr, count * 8))))


def run_kmod1_unicorn_proofs(data: bytes) -> Dict[str, Any]:
    """Execute 16 deterministic Unicorn x86_64 dynamic proofs on real
    peter_kernel_new.ko relocated machine code."""
    h = KoUnicornHarness(data)
    proofs: Dict[str, Any] = {}

    # Proof 1: parse_user_request 30-case opcode dispatch sweep
    dispatch_ok = 0
    for cmd, (exp_worker, exp_api, exp_cpu_off, exp_name) in EXPECTED_DISPATCH_TABLE.items():
        h.reset_logs()
        words = [cmd, 0, 10, 11, 12, 13]
        h.setup_slot(0, words)
        h.call("parse_user_request", rdi=0)
        kt = [e for e in h.events if e["api"].startswith("kthread_create_on_")]
        wk = [e for e in h.events if e["api"] == "wake_up_process"]
        assert len(kt) == 1 and len(wk) == 1, f"cmd=0x{cmd:02x}: {h.events}"
        assert kt[0]["api"] == exp_api and kt[0]["worker"] == exp_worker and kt[0]["name"] == exp_name
        if exp_cpu_off is not None:
            exp_cpu = words[exp_cpu_off // 8]
            assert kt[0]["cpu"] == exp_cpu, f"cmd=0x{cmd:02x} cpu mismatch"
        dispatch_ok += 1

    unknown_silent = 0
    for bad_cmd in (0x1A, 0x1B, 0xFF, 0xFFFFFFFF):
        h.reset_logs()
        h.setup_slot(0, [bad_cmd, 0])
        h.call("parse_user_request", rdi=0)
        assert len(h.events) == 0, f"unknown cmd=0x{bad_cmd:x} unexpectedly dispatched: {h.events}"
        unknown_silent += 1
    proofs["parse_user_request_sweep"] = {
        "valid_opcodes_verified": dispatch_ok,
        "unknown_opcodes_silent_hang": unknown_silent,
        "passed": dispatch_ok == 26 and unknown_silent == 4,
    }

    # Proof 2: kthread_create_on_cpu ERR_PTR(-EINVAL) -> wake_up_process oops
    err_einval = (1 << 64) - 22
    err_enomem = (1 << 64) - 12
    unchecked_wake_cmds = []
    for cmd in (0x02, 0x03, 0x12, 0x13):
        h.reset_logs()
        h.setup_slot(0, [cmd, 0, 5, 6, 7, 8])
        h.kthread_return_override = err_einval
        h.call("parse_user_request", rdi=0)
        wk = [e for e in h.events if e["api"] == "wake_up_process"]
        if len(wk) == 1 and wk[0]["task"] == err_einval:
            unchecked_wake_cmds.append(f"0x{cmd:02x}")
    # Verify 0x12 skips wakeup ONLY for -ENOMEM
    h.reset_logs()
    h.setup_slot(0, [0x12, 0, 1, 2])
    h.kthread_return_override = err_enomem
    h.call("parse_user_request", rdi=0)
    cpuid_enomem_skipped = not any(e["api"] == "wake_up_process" for e in h.events)
    assert unchecked_wake_cmds == ["0x02", "0x03", "0x12", "0x13"] and cpuid_enomem_skipped
    proofs["kthread_err_ptr_wakeup_bug"] = {
        "einval_passed_to_wake_up_process": unchecked_wake_cmds,
        "cpuid_skips_enomem_only": cpuid_enomem_skipped,
        "passed": True,
    }

    # Proof 3: mem_read64 (0x0a) split 2x readl
    h.reset_logs()
    req_ptr, mbox_ptr = h.setup_slot(0, [0x0A, 0, 0x12345678])
    h.uc.mem_write(h.MMIO_BASE + 0x678, struct.pack("<Q", 0x1122334455667788))
    h.mem_watches = {"mmio": (h.MMIO_BASE, 0x1000), "mbox": (mbox_ptr, 0x100)}
    rc = h.call("mem_read64", rdi=req_ptr)
    mmio_reads = [(off, sz) for tag, off, sz in h.mem_read_log if tag == "mmio"]
    mbox_writes = [(off, sz, val) for tag, off, sz, val in h.mem_write_log if tag == "mbox"]
    mb = h.read_mbox(mbox_ptr, 2)
    assert rc == 0x4D and mb == [1, 0x1122334455667788]
    assert mmio_reads == [(0x678, 4), (0x67C, 4)]
    assert [w[0] for w in mbox_writes] == [8, 0]
    proofs["mem_read64_split_readl"] = {
        "ioremap": [e for e in h.events if e["api"] == "ioremap"][0],
        "mmio_reads": mmio_reads,
        "mbox_write_offsets": [w[0] for w in mbox_writes],
        "ret": rc,
        "passed": True,
    }

    # Proof 4: mem_read32 (0x0c) done-before-result SMP race
    h.reset_logs()
    req_ptr, mbox_ptr = h.setup_slot(0, [0x0C, 0, 0x12345678])
    h.uc.mem_write(h.MMIO_BASE + 0x678, struct.pack("<I", 0xDEADBEEF))
    h.mem_watches = {"mmio": (h.MMIO_BASE, 0x1000), "mbox": (mbox_ptr, 0x100)}
    rc = h.call("mem_read32", rdi=req_ptr)
    mbox_writes = [(off, val) for tag, off, sz, val in h.mem_write_log if tag == "mbox"]
    mb = h.read_mbox(mbox_ptr, 2)
    assert rc == 0x4D and mb == [1, 0xDEADBEEF]
    assert mbox_writes == [(0, 1), (8, 0xDEADBEEF)]  # PROVES pt[0]=1 BEFORE pt[1]=res!
    proofs["mem_read32_done_before_result_race"] = {
        "mbox_write_sequence": [{"offset": o, "value": hex(v)} for o, v in mbox_writes],
        "ret": rc,
        "passed": True,
    }

    # Proof 5 & 6: mem_read16/8 & mem_write64/32/16/8
    mmio_other = {}
    for fname, cmd, w_bytes, val_in in (
        ("mem_read16", 0x0E, 2, 0xBEEF),
        ("mem_read8", 0x10, 1, 0xA5),
        ("mem_write64", 0x0B, 8, 0xAABBCCDDEEFF0011),
        ("mem_write32", 0x0D, 4, 0x12345678),
        ("mem_write16", 0x0F, 2, 0x5678),
        ("mem_write8", 0x11, 1, 0x5A),
    ):
        h.reset_logs()
        req_ptr, mbox_ptr = h.setup_slot(0, [cmd, 0, 0x98765432, val_in])
        if fname.startswith("mem_read"):
            h.uc.mem_write(h.MMIO_BASE + 0x432, struct.pack("<Q", val_in))
        h.mem_watches = {"mmio": (h.MMIO_BASE, 0x1000), "mbox": (mbox_ptr, 0x100)}
        rc = h.call(fname, rdi=req_ptr)
        assert rc == 0x4D
        if fname.startswith("mem_read"):
            mb = h.read_mbox(mbox_ptr, 2)
            assert mb == [1, val_in]
            r_sizes = [sz for tag, _, sz in h.mem_read_log if tag == "mmio"]
            assert r_sizes == [w_bytes]
            mmio_other[fname] = {"access_sizes": r_sizes, "result": hex(mb[1])}
        else:
            w_sizes = [sz for tag, _, sz, _ in h.mem_write_log if tag == "mmio"]
            assert w_sizes == [w_bytes]
            mmio_other[fname] = {"access_sizes": w_sizes, "done": h.read_mbox(mbox_ptr, 1)[0]}
    h.mem_watches = {}
    proofs["mmio_remaining_6_workers"] = {"workers": mmio_other, "passed": True}

    # Proof 7: MSR workers 0x00..0x03
    msr_results = {}
    for fname, cmd in (("read_msr", 0x00), ("RdmsrTx_kernel", 0x02)):
        h.reset_logs()
        h.msr_read_value = (0x11223344, 0x55667788)
        req_ptr, mbox_ptr = h.setup_slot(0, [cmd, 0, 0x198, 2])
        rc = h.call(fname, rdi=req_ptr)
        mb = h.read_mbox(mbox_ptr, 3)
        assert rc == 0x4D and mb == [1, 0x11223344, 0x55667788]
        assert h.msr_events == [{"op": "rdmsr", "rcx": 0x198, "rbx": h.msr_events[0]["rbx"], "rsi": h.msr_events[0]["rsi"]}]
        msr_results[fname] = {"pt1_eax": hex(mb[1]), "pt2_edx": hex(mb[2])}
    for fname, cmd in (("write_msr", 0x01), ("WrmsrTx_kernel", 0x03)):
        h.reset_logs()
        req_ptr, mbox_ptr = h.setup_slot(0, [cmd, 0, 0x199, 0xAABBCCDD, 0x00001234, 3])
        rc = h.call(fname, rdi=req_ptr)
        assert rc == 0x4D and h.read_mbox(mbox_ptr, 1) == [1]
        assert h.msr_events == [{"op": "wrmsr", "rcx": 0x199, "eax": 0xAABBCCDD, "edx": 0x1234}]
        msr_results[fname] = {"rcx": "0x199", "eax": "0xaabbccdd", "edx": "0x1234"}
    proofs["msr_workers"] = {"results": msr_results, "passed": True}

    # Proof 8: amd_read_special_address32 (0x19)
    h.reset_logs()
    h.msr_read_value = (0x13579BDF, 0x2468ACE0)
    req_ptr, mbox_ptr = h.setup_slot(0, [0x19, 0, 0x00050000])
    rc = h.call("amd_read_special_address32", rdi=req_ptr)
    mb = h.read_mbox(mbox_ptr, 3)
    assert rc == 0x4D and mb == [1, 0x13579BDF, 0x2468ACE0]
    assert h.msr_events == [{"op": "rdmsr", "rcx": 0xC0011012, "rbx": 0x50000, "rsi": 0}]
    proofs["amd_read_special_0x19"] = {
        "msr_event": h.msr_events[0],
        "pt_out": [hex(x) for x in mb],
        "passed": True,
    }

    # Proof 9: Port I/O workers 0x04..0x07
    io_results = {}
    h.reset_logs()
    h.in_port_handler = lambda port, sz: 0x3C if sz == 1 else 0xBEEF
    req_ptr, mbox_ptr = h.setup_slot(0, [0x04, 0, 0x80])
    assert h.call("ReadIoPortByte", rdi=req_ptr) == 0x4D and h.read_mbox(mbox_ptr, 2) == [1, 0x3C]
    io_results["ReadIoPortByte"] = h.io_events[:]

    h.reset_logs()
    h.in_port_handler = lambda port, sz: 0xBEEF
    req_ptr, mbox_ptr = h.setup_slot(0, [0x06, 0, 0x0B00])
    assert h.call("ReadIoPortWord", rdi=req_ptr) == 0x4D and h.read_mbox(mbox_ptr, 2) == [1, 0xBEEF]
    io_results["ReadIoPortWord"] = h.io_events[:]

    h.reset_logs()
    req_ptr, mbox_ptr = h.setup_slot(0, [0x05, 0, 0x80, 0xAB])
    assert h.call("WriteIoPortByte", rdi=req_ptr) == 0x4D and h.io_events == [("out", 0x80, 1, 0xAB)]
    io_results["WriteIoPortByte"] = h.io_events[:]

    h.reset_logs()
    req_ptr, mbox_ptr = h.setup_slot(0, [0x07, 0, 0x0B00, 0x1234])
    assert h.call("WriteIoPortWord", rdi=req_ptr) == 0x4D and h.io_events == [("out", 0x0B00, 2, 0x1234)]
    io_results["WriteIoPortWord"] = h.io_events[:]
    proofs["port_io_workers"] = {"results": io_results, "passed": True}

    # Proof 10: rdpci_function (0x08) conventional + extended missing-in & 0xdfffffff bug
    h.reset_logs()
    h.in_port_handler = lambda port, sz: 0x12348086 if port == 0xCFC else 0
    req_ptr, mbox_ptr = h.setup_slot(0, [0x08, 0, 1, 2, 3, 0x10])
    rc = h.call("rdpci_function", rdi=req_ptr)
    assert rc == 0x4D and h.read_mbox(mbox_ptr, 2) == [1, 0x12348086]
    assert h.io_events == [("out", 0xCF8, 4, 0x80011310), ("in", 0xCFC, 4, 0x12348086)]

    # Extended offset 0x104 on Intel host (0xCFC would return 0x8086 if read!)
    h.reset_logs()
    h.in_port_handler = lambda port, sz: 0x00008086 if port == 0xCFC else 0
    h.uc.mem_write(h.MMIO_BASE, struct.pack("<I", 0xCAFEBABE))
    req_ptr, mbox_ptr = h.setup_slot(0, [0x08, 0, 1, 2, 3, 0x104])
    rc = h.call("rdpci_function", rdi=req_ptr)
    ioremap_evt = [e for e in h.events if e["api"] == "ioremap"][0]
    exp_buggy_addr = (0xDFFFFFFF + (1 << 20) + (2 << 15) + (3 << 12) + 0x104) & 0xFFFFFFFF
    assert rc == 0x4D and h.io_events == [("out", 0xCF8, 4, 0x80000000)]  # NEVER reads 0xCFC!
    assert ioremap_evt["phys"] == exp_buggy_addr and ioremap_evt["size"] == 4
    rdpci_ext_io = [(d, hex(p), sz, hex(v)) for d, p, sz, v in h.io_events]

    # Conventional bit-smearing: dev=0, fn=8 spills bit 3 into dev=1, off=3 leaks bits [1:0] into 0xCF8
    h.reset_logs()
    h.in_port_handler = lambda port, sz: 0xFFFFFFFF if port == 0xCFC else 0
    req_ptr, mbox_ptr = h.setup_slot(0, [0x08, 0, 0, 0, 8, 3])
    rc = h.call("rdpci_function", rdi=req_ptr)
    assert rc == 0x4D and h.io_events[0] == ("out", 0xCF8, 4, 0x80000803)
    proofs["rdpci_function_bugs"] = {
        "conv_cf8_word": "0x80011310",
        "conv_unmasked_fn8_off3_cf8_word": hex(h.io_events[0][3]),
        "ext_io_events_missing_in_cfc": rdpci_ext_io,
        "ext_buggy_ioremap_phys": hex(ioremap_evt["phys"]),
        "ext_true_ecam_phys": hex(0xE0000000 + (1 << 20) + (2 << 15) + (3 << 12) + 0x104),
        "passed": True,
    }

    # Proof 11: wrpci_function (0x09) Intel decimal ECAM + AMD 0xdfffffff bug
    h.reset_logs()

    def intel_in_from_events(port: int, sz: int) -> int:
        outs = [v for d, p, _, v in h.io_events if d == "out" and p == 0xCF8]
        cf8 = outs[-1] if outs else 0
        if port == 0xCFC:
            if cf8 == 0x80000000:
                return 0x46608086
            if cf8 == 0x80000060:
                return 0xC0000001
        return 0

    h.in_port_handler = intel_in_from_events
    req_ptr, mbox_ptr = h.setup_slot(0, [0x09, 0, 1, 2, 3, 0x104, 0xDEADBEEF])
    rc = h.call("wrpci_function", rdi=req_ptr)
    intel_ioremap = [e for e in h.events if e["api"] == "ioremap"][0]
    exp_decimal_addr = (0xC0000000 + 1 * 1_000_000 + 2 * 32_000 + 3 * 4_000 + 0x104) & 0xFFFFFFFF
    assert rc == 0x4D and intel_ioremap["phys"] == exp_decimal_addr

    # AMD path (vendor ID 0x1022)
    h.reset_logs()
    h.in_port_handler = lambda port, sz: 0x14D81022 if port == 0xCFC else 0
    req_ptr, mbox_ptr = h.setup_slot(0, [0x09, 0, 1, 2, 3, 0x104, 0x11223344])
    rc = h.call("wrpci_function", rdi=req_ptr)
    amd_ioremap = [e for e in h.events if e["api"] == "ioremap"][0]
    assert rc == 0x4D and amd_ioremap["phys"] == exp_buggy_addr
    proofs["wrpci_function_bugs"] = {
        "intel_decimal_ioremap_phys": hex(intel_ioremap["phys"]),
        "intel_true_binary_ecam_phys": hex(0xC0000000 + (1 << 20) + (2 << 15) + (3 << 12) + 0x104),
        "amd_off_by_one_ioremap_phys": hex(amd_ioremap["phys"]),
        "passed": True,
    }

    # Proof 12: wait_ec_free & wait_obf infinite loop proofs
    h.reset_logs()
    h.in_port_handler = lambda port, sz: 0x00  # IBF clear
    h.call("wait_ec_free")
    ec_free_ok_reads = len(h.io_events)

    h.reset_logs()
    h.in_port_handler = lambda port, sz: 0x02  # IBF stuck set
    h.call("wait_ec_free", step_limit=15000)
    ec_free_stuck_reads = len(h.io_events)
    ec_free_stuck_hung = h.hit_step_limit

    h.reset_logs()
    h.in_port_handler = lambda port, sz: 0xFF  # floating bus
    h.call("wait_ec_free", step_limit=15000)
    ec_free_ff_hung = h.hit_step_limit

    h.reset_logs()
    h.in_port_handler = lambda port, sz: 0x00  # OBF stuck clear
    h.call("wait_obf", step_limit=15000)
    obf_stuck_reads = len(h.io_events)
    obf_stuck_hung = h.hit_step_limit

    h.reset_logs()
    h.in_port_handler = lambda port, sz: 0xFF  # floating bus -> fake 0xFF!
    obf_ff_val = h.call("wait_obf") & 0xFF
    assert ec_free_ok_reads == 1 and ec_free_stuck_hung and ec_free_stuck_reads > 1200
    assert ec_free_ff_hung and obf_stuck_hung and obf_stuck_reads > 1200 and obf_ff_val == 0xFF
    proofs["ec_poll_infinite_loop_bugs"] = {
        "wait_ec_free_ibf0_reads": ec_free_ok_reads,
        "wait_ec_free_ibf1_reads_before_cap": ec_free_stuck_reads,
        "wait_ec_free_0xff_infinite": ec_free_ff_hung,
        "wait_obf_obf0_reads_before_cap": obf_stuck_reads,
        "wait_obf_0xff_returns_fake_byte": hex(obf_ff_val),
        "passed": True,
    }

    # Proof 13: Read_ECRAM, Write_ECRAM, Read_ECRAM_BYTE, Write_ECRAM_BYTE port traces
    ec_traces = {}
    for fname, cmd, words in (
        ("Read_ECRAM", 0x14, [0x14, 0, 0x2A]),
        ("Write_ECRAM", 0x15, [0x15, 0, 0x2A, 0x77]),
        ("Read_ECRAM_BYTE", 0x16, [0x16, 0, 0x2A, 0x04]),
        ("Write_ECRAM_BYTE", 0x17, [0x17, 0, 0x2A, 0x04, 0x88]),
    ):
        h.reset_logs()
        h.in_port_handler = lambda port, sz: 0x01 if port == 0x66 else 0xAB
        req_ptr, mbox_ptr = h.setup_slot(0, words)
        rc = h.call(fname, rdi=req_ptr)
        assert rc == 0x4D
        if fname.startswith("Read_"):
            assert h.read_mbox(mbox_ptr, 2) == [1, 0xAB]
        else:
            assert h.read_mbox(mbox_ptr, 1) == [1]
        ec_traces[fname] = [(d, hex(p), hex(v)) for d, p, _, v in h.io_events if d == "out" or p == 0x62]
    assert ec_traces["Read_ECRAM_BYTE"] == [
        ("out", "0x66", "0x81"),
        ("out", "0x62", "0xff"),
        ("out", "0x62", "0x4"),
        ("out", "0x66", "0x80"),
        ("out", "0x62", "0x2a"),
        ("in", "0x62", "0xab"),
    ]
    assert ec_traces["Write_ECRAM_BYTE"] == [
        ("out", "0x66", "0x81"),
        ("out", "0x62", "0xff"),
        ("out", "0x62", "0x4"),
        ("out", "0x66", "0x81"),
        ("out", "0x62", "0x2a"),
        ("out", "0x62", "0x88"),
    ]
    proofs["ec_port_traces"] = {"traces": ec_traces, "passed": True}

    # Proof 14: RdCpuid_kernel (stale ECX!), Rdtsc_kernel, my_processor_cores
    h.reset_logs()
    req_ptr, mbox_ptr = h.setup_slot(0, [0x12, 0, 0x07, 0])
    rc = h.call("RdCpuid_kernel", rdi=req_ptr, rcx=0xCAFEBABE)
    mb = h.read_mbox(mbox_ptr, 5)
    assert rc == 0x4D and mb == [1, 0x000B0671, 0x01200800, 0x7FFAFBFF, 0xBFEBFBFF]
    assert h.cpuid_events == [{"eax_in": 0x07, "ecx_in": 0xCAFEBABE}]  # Stale RCX leaked into CPUID!
    cpuid_leaked_ecx = h.cpuid_events[0]["ecx_in"]

    h.reset_logs()
    req_ptr, mbox_ptr = h.setup_slot(0, [0x13, 0, 0])
    rc = h.call("Rdtsc_kernel", rdi=req_ptr)
    assert rc == 0x4D and h.read_mbox(mbox_ptr, 2) == [1, 0x0123456789ABCDEF]

    h.reset_logs()
    h.uc.mem_write(h.sym_addrs["__num_online_cpus"], struct.pack("<I", 4))
    cpu_info_sym = h.sym_addrs["cpu_info"]
    percpu_arr = h.sym_addrs["__per_cpu_offset"]
    expected_core_ids = [0, 0, 1, 1]
    for cpu_i, cid in enumerate(expected_core_ids):
        cpu_base = h.PERCPU_BASE + cpu_i * 0x400
        # my_processor_cores reads [__per_cpu_offset[i] + cpu_info + 0xf4]
        offset_val = (cpu_base - cpu_info_sym) & 0xFFFFFFFFFFFFFFFF
        h.uc.mem_write(percpu_arr + cpu_i * 8, struct.pack("<Q", offset_val))
        h.uc.mem_write(cpu_base + 0xF4, struct.pack("<I", cid))
    req_ptr, mbox_ptr = h.setup_slot(0, [0x18, 0])
    rc = h.call("my_processor_cores", rdi=req_ptr)
    mb2 = h.read_mbox(mbox_ptr, 2)
    cids_out = list(struct.unpack("<4I", bytes(h.uc.mem_read(mbox_ptr + 0x10, 16))))
    assert rc == 0x4D and mb2 == [1, 4] and cids_out == expected_core_ids
    proofs["cpu_info_workers"] = {
        "cpuid_leaked_stale_ecx": hex(cpuid_leaked_ecx),
        "rdtsc_combined": "0x123456789abcdef",
        "my_processor_cores_ids": cids_out,
        "passed": True,
    }

    # Proof 15 & 16: myinit, open, read (*off*8 OOB), write (>96 overflow), release, myexit double-free
    h.reset_logs()
    rc_init = h.call("myinit")
    init_ioremaps = [e for e in h.events if e["api"] == "ioremap"]
    init_iounmaps = [e for e in h.events if e["api"] == "iounmap"]
    assert rc_init == 0 and len(init_ioremaps) == 1 and init_ioremaps[0] == {"api": "ioremap", "phys": 0xFED80000, "size": 0x1000}
    assert len(init_iounmaps) == 0

    h.reset_logs()
    h.alloc_chrdev_rc = -16  # -EBUSY -> myinit returns hardcoded -1 (-EPERM)!
    rc_init_fail = h.call("myinit")
    assert (rc_init_fail & 0xFFFFFFFF) == 0xFFFFFFFF

    # open -> read (*off=0 & *off=1) -> release -> myexit double-free
    h.reset_logs()
    h.uc.mem_write(h.sym_addrs["num_users"], struct.pack("<I", 0))
    filp = h._alloc(0x100, 16)
    rc_open = h.call("open", rdi=0, rsi=filp)
    open_ioremaps = [e for e in h.events if e["api"] == "ioremap"]
    open_iounmaps = [e for e in h.events if e["api"] == "iounmap"]
    info_ptr = struct.unpack("<Q", bytes(h.uc.mem_read(filp + 0x18, 8)))[0]
    mbox_page = struct.unpack("<Q", bytes(h.uc.mem_read(info_ptr, 8)))[0]
    pdata_after_open = struct.unpack("<Q", bytes(h.uc.mem_read(h.sym_addrs["p_data_addr"], 8)))[0]
    seed_first4 = list(struct.unpack("<4Q", bytes(h.uc.mem_read(mbox_page, 32))))
    assert rc_open == 0 and open_ioremaps == [{"api": "ioremap", "phys": 0xFEDC0020, "size": 0x10000}]
    assert len(open_iounmaps) == 0 and pdata_after_open == info_ptr and seed_first4 == [0, 1, 2, 3]

    # read() at *off = 0 fixes p_data_addr[0] = mbox_page and returns 8
    h.reset_logs()
    ubuf = h._alloc(0x100, 16)
    off_ptr = h._alloc(16, 8)
    h.uc.mem_write(off_ptr, struct.pack("<Q", 0))
    rc_read0 = h.call("read", rdi=filp, rsi=ubuf, rdx=8, rcx=off_ptr)
    pdata_after_read = struct.unpack("<Q", bytes(h.uc.mem_read(h.sym_addrs["p_data_addr"], 8)))[0]
    assert rc_read0 == 8 and pdata_after_read == mbox_page

    # read() at *off = 1 copies from mbox_page + 8 (scaled *off*8 bug!)
    h.reset_logs()
    h.uc.mem_write(off_ptr, struct.pack("<Q", 1))
    rc_read1 = h.call("read", rdi=filp, rsi=ubuf, rdx=8, rcx=off_ptr)
    ctu = [e for e in h.events if e["api"] == "_copy_to_user"][0]
    assert rc_read1 == 8 and (ctu["from"] - mbox_page) == 8  # *off=1 -> byte offset 8!

    # write(len=104 > 96) calls __copy_overflow(96, 104) AND STILL dispatches cmd=0 (read_msr)!
    h.reset_logs()
    rc_write_ovf = h.call("write", rdi=filp, rsi=ubuf, rdx=104, rcx=off_ptr)
    ovf_evts = [e for e in h.events if e["api"] == "__copy_overflow"]
    kt_evts = [e for e in h.events if e["api"] == "kthread_create_on_node"]
    assert rc_write_ovf == 104 and ovf_evts == [{"api": "__copy_overflow", "size": 96, "count": 104}]
    assert len(kt_evts) == 1 and kt_evts[0]["worker"] == "read_msr"

    # release() frees mbox_page via free_pages, then myexit() calls kfree(mbox_page) -> double-free!
    h.reset_logs()
    rc_rel = h.call("release", rdi=0, rsi=filp)
    fp_evts = [e for e in h.events if e["api"] == "free_pages"]
    h.uc.mem_write(h.sym_addrs["num_users"], struct.pack("<I", 1))
    h.call("myexit")
    kf_evts = [e for e in h.events if e["api"] == "kfree" and e["addr"] == mbox_page]
    assert rc_rel == 0 and fp_evts == [{"api": "free_pages", "addr": mbox_page, "order": 0}]
    assert len(kf_evts) == 1

    proofs["lifecycle_fops_bugs"] = {
        "myinit_leaked_ioremap": "0xfed80000 (0x1000)",
        "myinit_failure_returns_minus_1": True,
        "open_leaked_ioremap": "0xfedc0020 (0x10000)",
        "open_pdata_points_to_mmap_info_before_read": True,
        "read_off1_scaled_byte_offset": ctu["from"] - mbox_page,
        "write_len104_dispatched_read_msr": True,
        "release_free_pages_then_myexit_kfree_same_page": True,
        "passed": True,
    }

    # Proof 15: mmap (6.17 offsets +0x48/+0x60) & vm_fault (NULL data returns 0; valid data lock-incs page+0x34)
    h.reset_logs()
    filp2 = h._alloc(0x100, 16)
    vma = h._alloc(0x100, 16)
    info2 = h._alloc(0x20, 16)
    h.uc.mem_write(filp2 + 0x18, struct.pack("<Q", info2))
    rc_mmap = h.call("mmap", rdi=filp2, rsi=vma)
    vma_ops_set = struct.unpack("<Q", bytes(h.uc.mem_read(vma + 0x48, 8)))[0]
    vma_priv_set = struct.unpack("<Q", bytes(h.uc.mem_read(vma + 0x60, 8)))[0]
    assert rc_mmap == 0 and vma_ops_set == h.sym_addrs["vm_ops"] and vma_priv_set == info2

    # vm_fault with info->data == NULL -> returns 0 (missing VM_FAULT_SIGBUS!) and vmf->page == NULL
    h.reset_logs()
    vmf = h._alloc(0x100, 16)
    h.uc.mem_write(vmf, struct.pack("<Q", vma))  # vmf->vma at +0x0
    h.uc.mem_write(info2, struct.pack("<Q", 0))  # info->data = NULL
    rc_vf_null = h.call("vm_fault", rdi=vmf)
    vmf_page_null = struct.unpack("<Q", bytes(h.uc.mem_read(vmf + 0x50, 8)))[0]
    assert rc_vf_null == 0 and vmf_page_null == 0

    # vm_fault with valid info->data -> lock inc [page+0x34] (0 -> 1) and vmf->page = page
    h.reset_logs()
    data_va = 0x10000  # small positive VA so (__phys_addr_nodebug >> 12) << 6 lands inside PERCPU_BASE+0x8000
    h.uc.mem_write(h.sym_addrs["page_offset_base"], struct.pack("<Q", 0))
    h.uc.mem_write(h.sym_addrs["vmemmap_base"], struct.pack("<Q", h.PERCPU_BASE + 0x8000))
    exp_page_struct = (h.PERCPU_BASE + 0x8000) + ((data_va >> 12) << 6)
    h.uc.mem_write(exp_page_struct, b"\x00" * 64)
    h.uc.mem_write(info2, struct.pack("<Q", data_va))
    rc_vf_ok = h.call("vm_fault", rdi=vmf)
    vmf_page_ok = struct.unpack("<Q", bytes(h.uc.mem_read(vmf + 0x50, 8)))[0]
    page_refcnt = struct.unpack("<I", bytes(h.uc.mem_read(exp_page_struct + 0x34, 4)))[0]
    assert rc_vf_ok == 0 and vmf_page_ok == exp_page_struct and page_refcnt == 1
    proofs["mmap_and_vm_fault_617_abi"] = {
        "mmap_vm_ops_offset": "0x48",
        "mmap_vm_private_data_offset": "0x60",
        "vm_fault_null_data_returns_zero_bug": True,
        "vm_fault_page_offset": "0x50",
        "vm_fault_lock_inc_refcount": page_refcnt,
        "passed": True,
    }

    return proofs


# ---------------------------------------------------------------------------
# Stage 4: Read-Only Port Source Comparison & 3.A Hardening Guard
# ---------------------------------------------------------------------------

def audit_port_sources(repo_root: Path) -> Dict[str, Any]:
    """Strictly read-only verification of port/kmod, port/abi, port/hal, and
    GUI hardware adapter against peter_kernel_new.ko findings and 3.A rules."""
    kmod_c = repo_root / "port/kmod/octool_hwio.c"
    bus_h = repo_root / "port/kmod/octool_bus_access.h"
    abi_h = repo_root / "port/abi/octool_hwio_abi.h"
    caps_h = repo_root / "port/abi/octool_hwio_caps.h"
    hal_c = repo_root / "port/hal/octool_hwio.c"
    kbuild = repo_root / "port/kmod/Kbuild"
    gui_hw_cpp = repo_root / "gui/core/hardware.cpp"
    gui_linux_cpp = repo_root / "gui/platform/linux_hwio.cpp"

    if not kmod_c.exists():
        return {"present": False, "checks": {}, "deltas": []}

    kmod_txt = kmod_c.read_text(encoding="utf-8")
    bus_txt = bus_h.read_text(encoding="utf-8")
    abi_txt = abi_h.read_text(encoding="utf-8")
    caps_txt = caps_h.read_text(encoding="utf-8")
    hal_txt = hal_c.read_text(encoding="utf-8")
    kbuild_txt = kbuild.read_text(encoding="utf-8") if kbuild.exists() else ""
    gui_hw_txt = gui_hw_cpp.read_text(encoding="utf-8") if gui_hw_cpp.exists() else ""
    gui_linux_txt = gui_linux_cpp.read_text(encoding="utf-8") if gui_linux_cpp.exists() else ""

    checks = {
        # 3.A Mandatory Security Hardening Checks
        "rule_3a_0x19_returns_eopnotsupp": bool(
            re.search(r"#define\s+OCTOOL_LEGACY_UNEXPOSED_AMD_SPECIAL\s+0x19ULL", kmod_txt)
            and re.search(r"case\s+OCTOOL_LEGACY_UNEXPOSED_AMD_SPECIAL:\s*rc\s*=\s*-EOPNOTSUPP;", kmod_txt)
        ),
        "rule_3a_ec_via_acpi_only": (
            "ec_read(" in bus_txt
            and "ec_write(" in bus_txt
            and "octool_ec_lock" in bus_txt
            and "inb(0x66" not in kmod_txt
            and "inb(0x66" not in bus_txt
            and "outb(" not in bus_txt
        ),
        "cap_sys_rawio_and_admin_gate": (
            "capable(CAP_SYS_RAWIO)" in kmod_txt and "capable(CAP_SYS_ADMIN)" in kmod_txt
        ),
        "owner_this_module_set": (
            ".owner\t\t= THIS_MODULE" in kmod_txt and "hwio_cdev.owner = THIS_MODULE" in kmod_txt
        ),
        "smp_wmb_before_done": (
            "smp_wmb();" in kmod_txt and "WRITE_ONCE(mbox[OCTOOL_MBOX_DONE]" in kmod_txt
        ),
        "kref_vma_lifecycle": (
            "kref_init(&ctx->ref)" in kmod_txt
            and "remap_pfn_range(" in kmod_txt
            and "VM_DONTDUMP | VM_DONTEXPAND" in kmod_txt
        ),
        "single_readq_and_2page_mmio_bounds": (
            "readq(addr)" in kmod_txt and "(2UL * PAGE_SIZE)" in kmod_txt
        ),
        "safe_msr_and_cpu_online": (
            "rdmsr_safe_on_cpu(" in kmod_txt
            and "wrmsr_safe_on_cpu(" in kmod_txt
            and "cpu_online(cpu)" in kmod_txt
        ),
        "pci_core_extended_4096_trylock": (
            "OCTOOL_PCI_CFG_SPACE_EXP_SIZE 4096U" in bus_txt
            and "pci_cfg_access_trylock(pdev)" in bus_txt
            and "pdev->cfg_size" in bus_txt
        ),
        "ioctl_get_caps_v1_additive": (
            "OCTOOL_HWIO_GET_CAPS_V1" in kmod_txt
            and "_IOR('O', 0x80, struct octool_hwio_caps)" in caps_txt
            and "return -ENOTTY;" in kmod_txt
        ),
        "legacy_mmio_opcodes_0x0a_0x11_intact": all(
            tok in abi_txt
            for tok in (
                "OCTOOL_OP_RD_MEM64  0x0aULL",
                "OCTOOL_OP_WR_MEM64  0x0bULL",
                "OCTOOL_OP_RD_MEM32  0x0cULL",
                "OCTOOL_OP_WR_MEM32  0x0dULL",
                "OCTOOL_OP_RD_MEM16  0x0eULL",
                "OCTOOL_OP_WR_MEM16  0x0fULL",
                "OCTOOL_OP_RD_MEM8   0x10ULL",
                "OCTOOL_OP_WR_MEM8   0x11ULL",
            )
        ),
        "hal_caps_v1_and_stage_diag": (
            "OCTOOL_HWIO_GET_CAPS_V1" in hal_txt and "HWIO_MOD_READY" in hal_txt
        ),
        # Wave 2 Benign Compatibility Gap Observations
        "gap_gui_hardware_pci_still_256b": (
            "r.address > 255 || r.address + static_cast<std::uint64_t>(r.width) > 256" in gui_hw_txt
        ),
        "gap_gui_linux_hwio_ec_bank_unwired": (
            bool(gui_linux_txt) and "hwio_ec_bank_read" not in gui_linux_txt
        ),
        "gap_kbuild_missing_vm_flags_set_probe": (
            bool(kbuild_txt) and "PK_HAS_VM_FLAGS_SET" not in kbuild_txt
        ),
        "gap_cpu_cores_no_topology_array": (
            "case OCTOOL_OP_CPU_CORES:" in kmod_txt and "cpu_data(" not in kmod_txt
        ),
    }

    deltas = [
        {
            "id": "D-01",
            "area": "Opcode 0x19 (amd_read_special_address32 / MSR 0xC0011012)",
            "classification": "Intentional Security Hardening",
            "rule": "3.A (NEVER weaken)",
            "summary": "peter_kernel_new.ko executes unprotected raw rdmsr 0xC0011012 (RBX=addr, RSI=0, 0 __ex_table); octool_hwio.c explicitly refuses 0x19 with -EOPNOTSUPP.",
        },
        {
            "id": "D-02",
            "area": "EC RAM (0x14..0x17) -> ACPI ec_read/ec_write (0x50..0x53)",
            "classification": "Intentional Security Hardening",
            "rule": "3.A (NEVER weaken)",
            "summary": "peter_kernel_new.ko bangs unlocked raw ports 0x62/0x66 with broken eax-clobber infinite loops; octool_hwio.c uses ACPI ec_read/ec_write under octool_ec_lock.",
        },
        {
            "id": "D-03",
            "area": "Capability gate, fops.owner/cdev.owner, noop_llseek, zero rogue insmod/open MMIO",
            "classification": "Intentional Security Hardening",
            "rule": "Core hardening",
            "summary": "Fixes 0 capability checks, NULL fops.owner allowing rmmod-while-open, and unconditional leaked ioremap(0xFED80000 / 0xFEDC0020).",
        },
        {
            "id": "D-04",
            "area": "Mailbox lifecycle (kref + remap_pfn_range + VM_DONTDUMP|VM_DONTEXPAND) & read/write bounds",
            "classification": "Intentional Security Hardening",
            "rule": "Core hardening",
            "summary": "Eliminates 1000-slot global races, read() *off*8 OOB, write() >96 unchecked copy_from_user, vm_fault NULL/6.17 folio_test_slab trap, and release/myexit double-free.",
        },
        {
            "id": "D-05",
            "area": "Synchronous dispatch + smp_wmb() + negative errno completion word + additive GET_CAPS_V1 ioctl",
            "classification": "Intentional Security Hardening",
            "rule": "Core hardening",
            "summary": "Eliminates per-request kthread leaks, wake_up_process(ERR_PTR) oops, silent hang on unknown cmd >= 0x1a, and mem_read32 pt[0]-before-pt[1] SMP race.",
        },
        {
            "id": "D-06",
            "area": "MMIO readq() atomicity + 2-page crossing bounds + ioremap NULL -> -ENOMEM",
            "classification": "Intentional Security Hardening",
            "rule": "Core hardening",
            "summary": "Fixes peter_kernel_new.ko mem_read64 split 2x readl, 1-page crossing OOB page fault, and unchecked ioremap NULL deref.",
        },
        {
            "id": "D-07",
            "area": "MSR safe_on_cpu + CPUID subleaf + 16-bit I/O range check + PCI core 4096B trylock",
            "classification": "Intentional Security Hardening",
            "rule": "Core hardening",
            "summary": "Fixes raw rdmsr/wrmsr #GP oops, CPUID stale ECX subleaf, unlocked CF8/CFC, rdpci missing in(0xCFC), wrpci decimal ECAM & 0xDFFFFFFF off-by-one.",
        },
        {
            "id": "D-08",
            "area": "Legacy MMIO wire contract (0x0a..0x11), 96B request, 4KiB mailbox slot[0]/slot[1], /dev/mydev, zero kernel SMBus ioctl",
            "classification": "Exact Parity",
            "rule": "Wire compatibility",
            "summary": "Success-path MMIO wire layout, device node default, and userspace-driven SMBus architecture match 100%.",
        },
        {
            "id": "D-09",
            "area": "gui/core/hardware.cpp PCI offset limit (256 B vs port/kmod & port/hal 4096 B)",
            "classification": "Benign Hardware Compatibility Gap (Wave 2)",
            "rule": "Wave 2 candidate",
            "summary": "port/kmod & port/hal already support PCIe extended config 0x100..0xFFF safely via pdev->cfg_size, but gui/core/hardware.cpp:24-25 still clamps Space::Pci to <= 255.",
        },
        {
            "id": "D-10",
            "area": "gui/platform/linux_hwio.cpp atomic banked EC (hwio_ec_bank_read/write) wiring",
            "classification": "Benign Hardware Compatibility Gap (Wave 2)",
            "rule": "Wave 2 candidate",
            "summary": "port/kmod (0x52/0x53) & port/hal implement atomic ACPI-mutex banked EC, but LinuxHardwareBackend currently exposes only unbanked hwio_ec_read/write.",
        },
        {
            "id": "D-11",
            "area": "OCTOOL_OP_CPU_CORES (0x60) omits per-CPU core_id array from legacy 0x18",
            "classification": "Benign Hardware Compatibility Gap (Wave 2)",
            "rule": "Non-blocking (sysfs)",
            "summary": "Userspace reads /sys/devices/system/cpu/cpuN/topology/core_id unprivileged; no kernel ABI change required unless topology offload is desired.",
        },
        {
            "id": "D-12",
            "area": "port/kmod/Kbuild missing compile-time PK_HAS_VM_FLAGS_SET probe",
            "classification": "Benign Hardware Compatibility Gap (Wave 2)",
            "rule": "Wave 2 candidate",
            "summary": "octool_hwio.c already honors PK_HAS_VM_FLAGS_SET, but Kbuild only probes class_create and tsc; adding a Kbuild probe hardens non-RHEL <6.3 backport kernels.",
        },
        {
            "id": "D-13",
            "area": "PCI Domain > 0 (multi-segment server platforms)",
            "classification": "Benign Hardware Compatibility Gap (Wave 2)",
            "rule": "Future additive",
            "summary": "Both peter_kernel_new.ko and octool_pci_access target PCI domain 0 only; multi-segment Xeon/Threadripper platforms could add domain selection additively.",
        },
    ]

    hardening_ok = all(
        checks[k] for k in checks if not k.startswith("gap_")
    )
    return {
        "present": True,
        "hardening_3a_and_core_passed": hardening_ok,
        "checks": checks,
        "deltas": deltas,
    }


# ---------------------------------------------------------------------------
# Stage 5: CI-Safe Synthetic ET_REL Builder & --selftest (ZERO binary slices!)
# ---------------------------------------------------------------------------

def _build_synthetic_et_rel(
    *,
    populate_ioctl: bool = False,
    reverse_mem32_order: bool = True,
    split_mem64: bool = True,
    clobber_ec_loop: bool = True,
    add_spinlock_import: bool = False,
) -> bytes:
    """Build a minimal valid little-endian x86_64 ET_REL .ko purely from
    hand-assembled synthetic instructions (ZERO bytes from shipped binaries)."""
    # Synthetic tiny x86_64 machine-code routines:
    # 1. mem_read32: either [rdx]=1 then [rdx+8]=rcx (buggy) or [rdx+8]=rcx then [rdx]=1 (clean)
    if reverse_mem32_order:
        code_mem32 = (
            b"\x48\xc7\x02\x01\x00\x00\x00"  # mov qword ptr [rdx], 1
            b"\x48\x89\x4a\x08"              # mov qword ptr [rdx + 8], rcx
            b"\xb8\x4d\x00\x00\x00"          # mov eax, 0x4d
            b"\xc3"                          # ret
        )
    else:
        code_mem32 = (
            b"\x48\x89\x4a\x08"              # mov qword ptr [rdx + 8], rcx
            b"\x48\xc7\x02\x01\x00\x00\x00"  # mov qword ptr [rdx], 1
            b"\xb8\x4d\x00\x00\x00"          # mov eax, 0x4d
            b"\xc3"                          # ret
        )

    # 2. mem_read64: either split 2x 32-bit mov + shl 0x20 or single 64-bit mov
    if split_mem64:
        code_mem64 = (
            b"\x8b\x13"                      # mov edx, dword ptr [rbx]
            b"\x8b\x5b\x04"                  # mov ebx, dword ptr [rbx + 4]
            b"\x48\xc1\xe3\x20"              # shl rbx, 0x20
            b"\x48\x09\xd3"                  # or rbx, rdx
            b"\xc3"                          # ret
        )
    else:
        code_mem64 = (
            b"\x48\x8b\x1b"                  # mov rbx, qword ptr [rbx]
            b"\xc3"                          # ret
        )

    # 3. wait_ec_free: either broken eax-clobber infinite loop or bounded rcx loop
    if clobber_ec_loop:
        code_wait_ec = (
            b"\xb8\xe8\x03\x00\x00"          # mov eax, 0x3e8
            # loop (+5):
            b"\xba\x66\x00\x00\x00"          # mov edx, 0x66
            b"\x48\x31\xc0"                  # xor rax, rax (clobbers counter!)
            b"\xec"                          # in al, dx
            b"\x83\xe8\x01"                  # sub eax, 1
            b"\x75\xf2"                      # jne -14 (back to +5)
            b"\xc3"                          # ret
        )
    else:
        code_wait_ec = (
            b"\xb9\x04\x00\x00\x00"          # mov ecx, 4
            # loop (+5):
            b"\xba\x66\x00\x00\x00"          # mov edx, 0x66
            b"\xec"                          # in al, dx
            b"\x83\xe9\x01"                  # sub ecx, 1
            b"\x75\xf5"                      # jne -11 (back to +5)
            b"\xc3"                          # ret
        )

    # 4. amd_read_special_address32: movabs rcx, 0xc0011012; rdmsr; ret
    code_amd_special = (
        b"\x48\xb9\x12\x10\x01\xc0\x00\x00\x00\x00"  # movabs rcx, 0xc0011012
        b"\x0f\x32"                                  # rdmsr
        b"\xc3"                                      # ret
    )

    # 5. open / ioctl stub: xor eax, eax; ret
    code_open = b"\x31\xc0\xc3"

    # Assemble .text with 16-byte alignment between functions
    text = bytearray()
    offsets: Dict[str, Tuple[int, int]] = {}
    for fname, blob in (
        ("mem_read32", code_mem32),
        ("mem_read64", code_mem64),
        ("wait_ec_free", code_wait_ec),
        ("amd_read_special_address32", code_amd_special),
        ("open", code_open),
    ):
        while len(text) % 16:
            text.append(0x90)
        off = len(text)
        text.extend(blob)
        offsets[fname] = (off, len(blob))

    # .rodata: synthetic 272-byte fops object (Linux 6.17 offsets: open=104, unlocked_ioctl=80)
    rodata = bytearray(272)
    modinfo = b"name=synth_kmod\x00license=GPL\x00vermagic=6.17.0-synth SMP\x00"

    # __versions: 64-byte entries
    ver_names = ["ioremap", "iounmap"]
    if add_spinlock_import:
        ver_names.append("_raw_spin_lock")
    versions = bytearray()
    for vn in ver_names:
        entry = bytearray(64)
        struct.pack_into("<Q", entry, 0, 0x12345678)
        bname = vn.encode("ascii")
        entry[8:8 + len(bname)] = bname
        versions.extend(entry)

    # String tables
    strtab = bytearray(b"\x00")
    def add_str(buf: bytearray, s: str) -> int:
        pos = len(buf)
        buf.extend(s.encode("ascii") + b"\x00")
        return pos

    # Sections layout:
    # 0: NULL
    # 1: .text
    # 2: .rodata
    # 3: .rela.rodata
    # 4: .modinfo
    # 5: __versions
    # 6: .symtab
    # 7: .strtab
    # 8: .shstrtab
    shstrtab = bytearray(b"\x00")
    sh_names = {
        ".text": add_str(shstrtab, ".text"),
        ".rodata": add_str(shstrtab, ".rodata"),
        ".rela.rodata": add_str(shstrtab, ".rela.rodata"),
        ".modinfo": add_str(shstrtab, ".modinfo"),
        "__versions": add_str(shstrtab, "__versions"),
        ".symtab": add_str(shstrtab, ".symtab"),
        ".strtab": add_str(shstrtab, ".strtab"),
        ".shstrtab": add_str(shstrtab, ".shstrtab"),
    }

    # Build .symtab (Elf64_Sym = 24 bytes: st_name I, st_info B, st_other B, st_shndx H, st_value Q, st_size Q)
    syms: List[bytes] = [b"\x00" * 24]  # index 0 = STN_UNDEF
    # Local symbol: fops (index 1)
    syms.append(struct.pack("<IBBHQQ", add_str(strtab, "fops"), (0 << 4) | 1, 0, 2, 0, 272))
    first_global = len(syms)
    sym_idx: Dict[str, int] = {}
    for fname, (foff, fsz) in offsets.items():
        sym_idx[fname] = len(syms)
        syms.append(struct.pack("<IBBHQQ", add_str(strtab, fname), (1 << 4) | 2, 0, 1, foff, fsz))
    for vn in ver_names:
        syms.append(struct.pack("<IBBHQQ", add_str(strtab, vn), (1 << 4) | 0, 0, 0, 0, 0))
    symtab_bytes = b"".join(syms)

    # .rela.rodata: open at +104, optionally unlocked_ioctl at +80
    rela_rodata = bytearray()
    rela_rodata.extend(struct.pack("<QQq", 104, (sym_idx["open"] << 32) | R_X86_64_64, 0))
    if populate_ioctl:
        rela_rodata.extend(struct.pack("<QQq", 80, (sym_idx["open"] << 32) | R_X86_64_64, 0))

    # Assemble ELF64 file
    sec_blobs = [
        ("", 0, 0, 0, 0, 0, 0, b""),
        (".text", 1, 6, 0, 0, 16, 0, bytes(text)),
        (".rodata", 1, 2, 0, 0, 8, 0, bytes(rodata)),
        (".rela.rodata", 4, 0x40, 6, 2, 8, 24, bytes(rela_rodata)),
        (".modinfo", 1, 2, 0, 0, 1, 0, modinfo),
        ("__versions", 1, 2, 0, 0, 8, 0, bytes(versions)),
        (".symtab", 2, 0, 7, first_global, 8, 24, symtab_bytes),
        (".strtab", 3, 0, 0, 0, 1, 0, bytes(strtab)),
        (".shstrtab", 3, 0, 0, 0, 1, 0, bytes(shstrtab)),
    ]

    ehdr_size = 64
    body = bytearray(ehdr_size)
    shdrs = bytearray()
    for sname, stype, sflags, slink, sinfo, salign, sentsz, sblob in sec_blobs:
        if stype == 0:
            off = 0
        else:
            while len(body) % max(salign, 1):
                body.append(0)
            off = len(body)
            body.extend(sblob)
        shdrs.extend(struct.pack(
            "<IIQQQQIIQQ",
            sh_names.get(sname, 0),
            stype,
            sflags,
            0,
            off,
            len(sblob),
            slink,
            sinfo,
            salign,
            sentsz,
        ))

    while len(body) % 8:
        body.append(0)
    shoff = len(body)
    body.extend(shdrs)

    # Patch ELF64 header
    e_ident = b"\x7fELF\x02\x01\x01" + b"\x00" * 9
    struct.pack_into(
        "<16sHHIQQQIHHHHHH",
        body,
        0,
        e_ident,
        1,          # ET_REL
        62,         # EM_X86_64
        1,          # EV_CURRENT
        0,          # e_entry
        0,          # e_phoff
        shoff,      # e_shoff
        0,          # e_flags
        ehdr_size,  # e_ehsize
        0,          # e_phentsize
        0,          # e_phnum
        64,         # e_shentsize
        len(sec_blobs),
        8,          # e_shstrndx (.shstrtab)
    )
    return bytes(body)


def run_selftest(repo_root: Path) -> Dict[str, Any]:
    """CI-safe self-test exercising synthetic ET_REL analysis, mutation
    detectors, Unicorn emulation, and port/ 3.A hardening verification."""
    results: Dict[str, Any] = {
        "mode": "selftest",
        "engines": {
            "pyelftools": HAVE_ELFTOOLS,
            "capstone": HAVE_CAPSTONE,
            "unicorn": HAVE_UNICORN,
        },
        "checks": {},
    }

    synth_fops_layout = {"open": 104, "unlocked_ioctl": 80, "compat_ioctl": 88}

    # 1. Pure synthetic ET_REL ELF + Capstone + mutation detector proofs
    if HAVE_ELFTOOLS and HAVE_CAPSTONE:
        buggy_ko = _build_synthetic_et_rel(
            populate_ioctl=False,
            reverse_mem32_order=True,
            split_mem64=True,
            clobber_ec_loop=True,
            add_spinlock_import=False,
        )
        rep_buggy = analyze_ko_bytes(
            buggy_ko, "synthetic-buggy.ko", fops_layout_override=synth_fops_layout
        )
        assert rep_buggy["incomplete_decodes"] == []
        assert rep_buggy["fops"]["slots"]["unlocked_ioctl"]["null"] is True
        assert rep_buggy["fops"]["slots"]["open"]["target"] == "open"
        assert rep_buggy["findings"]["mem_read32_done_before_result"] is True
        assert rep_buggy["findings"]["mem_read64_split_readl"] is True
        assert len(rep_buggy["findings"]["wait_ec_clobber_loops"]) == 1
        assert rep_buggy["findings"]["amd_special_0xc0011012_sites"] == ["amd_read_special_address32"]
        assert rep_buggy["findings"]["lock_imports"] == []
        results["checks"]["synthetic_buggy_detectors"] = True

        # Negative mutation: clean implementation + populated ioctl + spinlock import
        clean_ko = _build_synthetic_et_rel(
            populate_ioctl=True,
            reverse_mem32_order=False,
            split_mem64=False,
            clobber_ec_loop=False,
            add_spinlock_import=True,
        )
        rep_clean = analyze_ko_bytes(
            clean_ko, "synthetic-mutated.ko", fops_layout_override=synth_fops_layout
        )
        assert rep_clean["fops"]["slots"]["unlocked_ioctl"]["null"] is False
        assert rep_clean["findings"]["mem_read32_done_before_result"] is False
        assert rep_clean["findings"]["mem_read64_split_readl"] is False
        assert rep_clean["findings"]["wait_ec_clobber_loops"] == []
        assert rep_clean["findings"]["lock_imports"] == ["_raw_spin_lock"]
        results["checks"]["synthetic_mutation_sensitivity"] = True

        # 2. Unicorn dynamic execution on synthetic ET_REL
        if HAVE_UNICORN:
            h_bug = KoUnicornHarness(buggy_ko)
            mbox = h_bug._alloc(0x100, 0x100)
            h_bug.mem_watches = {"mbox": (mbox, 0x100)}
            rc = h_bug.call("mem_read32", rdx=mbox, rcx=0x12345678)
            assert rc == 0x4D
            assert [o for _, o, _, _ in h_bug.mem_write_log] == [0, 8]

            # Broken wait_ec_free hits step cap on port 0x66 returning 0x02
            h_bug.reset_logs()
            h_bug.in_port_handler = lambda port, sz: 0x02
            h_bug.call("wait_ec_free", step_limit=2000)
            assert h_bug.hit_step_limit is True

            # Clean wait_ec_free terminates cleanly in 4 reads
            h_cln = KoUnicornHarness(clean_ko)
            h_cln.in_port_handler = lambda port, sz: 0x02
            h_cln.call("wait_ec_free", step_limit=2000)
            assert h_cln.hit_step_limit is False and len(h_cln.io_events) == 4

            # Synthetic amd_read_special_address32 invokes rdmsr on 0xC0011012
            h_bug.reset_logs()
            h_bug.call("amd_read_special_address32")
            assert len(h_bug.msr_events) == 1 and h_bug.msr_events[0]["rcx"] == 0xC0011012
            results["checks"]["synthetic_unicorn_replays"] = True

    # 3. Port source 3.A hardening audit (strictly read-only, works in CI checkout)
    port_audit = audit_port_sources(repo_root)
    if port_audit["present"]:
        assert port_audit["hardening_3a_and_core_passed"] is True, port_audit["checks"]
        results["checks"]["port_3a_hardening"] = True
        results["port_checks_count"] = len(port_audit["checks"])
    else:
        results["checks"]["port_3a_hardening"] = "skipped_no_port_tree"

    results["passed"] = True
    return results


# ---------------------------------------------------------------------------
# CLI Entry Point
# ---------------------------------------------------------------------------

def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kmod-dir", type=Path, help="Directory containing *.ko modules (e.g. octool-linux)")
    parser.add_argument("--index", type=int, default=TARGET_KMOD_INDEX, help="Sorted *.ko index (default: 1)")
    parser.add_argument("--repo-root", type=Path, default=Path(__file__).resolve().parents[2],
                        help="Repository root for read-only port/ comparison")
    parser.add_argument("--selftest", action="store_true", help="Run CI-safe synthetic self-test")
    parser.add_argument("--json", type=Path, help="Optional JSON report output path")
    args = parser.parse_args(argv)

    if not args.selftest and not args.kmod_dir:
        parser.error("specify --selftest and/or --kmod-dir <dir>")

    report: Dict[str, Any] = {"schema": "r10-kmod-1-rea/v1"}

    if args.selftest:
        st = run_selftest(args.repo_root.resolve())
        report["selftest"] = st
        print(
            f"[selftest] PASS engines={st['engines']} checks={st['checks']}"
        )

    if args.kmod_dir:
        if not (HAVE_ELFTOOLS and HAVE_CAPSTONE and HAVE_UNICORN):
            raise SystemExit("ERROR: --kmod-dir mode requires pyelftools, capstone, and unicorn")
        ko_files = sorted(args.kmod_dir.glob("*.ko"), key=lambda p: p.name)
        if args.index < 0 or args.index >= len(ko_files):
            raise SystemExit(
                f"ERROR: index {args.index} out of range for {len(ko_files)} *.ko files in {args.kmod_dir}"
            )
        target = ko_files[args.index]
        data = target.read_bytes()

        static_rep = analyze_ko_bytes(data, target.name)
        if target.name == EXPECTED_KMOD1_NAME:
            assert static_rep["sha256"] == EXPECTED_KMOD1_SHA256, "unexpected peter_kernel_new.ko SHA-256"
            assert static_rep["bytes"] == EXPECTED_KMOD1_SIZE, "unexpected peter_kernel_new.ko byte size"
            assert static_rep["function_count"] == 45, f"expected 45 funcs, got {static_rep['function_count']}"
            assert static_rep["pfx_stub_count"] == 45 and static_rep["pfx_all_nop"]
            assert static_rep["incomplete_decodes"] == []
            assert static_rep["fops"]["slots"]["unlocked_ioctl"]["null"] is True
            assert static_rep["fops"]["slots"]["compat_ioctl"]["null"] is True
            assert static_rep["fops"]["slots"]["owner"]["null"] is True
            assert static_rep["ksymtab_sections"] == []
            assert static_rep["extable_sections"] == []
            assert static_rep["findings"]["smbus_imports"] == []
            assert static_rep["findings"]["lock_imports"] == []
            assert static_rep["findings"]["delay_imports"] == []

        unicorn_rep = run_kmod1_unicorn_proofs(data)
        port_rep = audit_port_sources(args.repo_root.resolve())

        report["kmod_analysis"] = {
            "sorted_ko_list": [p.name for p in ko_files],
            "selected_index": args.index,
            "static": static_rep,
            "unicorn_proofs": unicorn_rep,
            "port_comparison": port_rep,
        }
        print(
            f"[kmod-dir] PASS target={target.name} sha256={static_rep['sha256'][:16]} "
            f"funcs={static_rep['function_count']} (+{static_rep['pfx_stub_count']} pfx) "
            f"ioctls=0 unicorn_proofs={len(unicorn_rep)}/{len(unicorn_rep)} "
            f"port_3a_ok={port_rep.get('hardening_3a_and_core_passed')}"
        )

    if args.json:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_bytes((json.dumps(report, indent=2) + "\n").encode("utf-8"))

    return 0


if __name__ == "__main__":
    sys.exit(main())

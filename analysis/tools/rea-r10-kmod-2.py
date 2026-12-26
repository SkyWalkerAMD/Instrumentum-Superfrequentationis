#!/usr/bin/env python3
"""R10 Track 4 Worker 3: Deep REA for sorted *.ko index [2] + 3-Module Cross-Matrix.

Strictly read-only static (pyelftools + capstone) and sandboxed concrete
emulation (unicorn x86-64) inspector for legacy kernel module ET_REL objects
compared against the hardened clean-room port/kmod/octool_hwio.c and
port/hal/octool_hwio.c implementation.

Safety & policy invariants:
  - Never loads, executes on host, or modifies any .ko file.
  - Strictly read-only on octool-linux/, port/, gui/, cli/.
  - Zero raw binary slices from vendor .ko modules embedded in this script.
  - Supports both `--kmod-dir octool-linux` and CI-safe `--selftest`.
  - Preserves 3.A hardening invariants (0x19 -> -EOPNOTSUPP, EC via ACPI).
"""
import argparse
import hashlib
import io
import json
from pathlib import Path
import re
import struct
import sys

try:
    from elftools.elf.elffile import ELFFile
    from elftools.elf.relocation import RelocationSection
    HAS_PYELFTOOLS = True
except ImportError:
    ELFFile = None
    RelocationSection = None
    HAS_PYELFTOOLS = False

try:
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64
    HAS_CAPSTONE = True
except ImportError:
    Cs = None
    CS_ARCH_X86 = None
    CS_MODE_64 = None
    HAS_CAPSTONE = False

try:
    from unicorn import (
        Uc,
        UC_ARCH_X86,
        UC_MODE_64,
        UC_PROT_ALL,
        UC_HOOK_CODE,
        UC_HOOK_INSN,
        UC_HOOK_MEM_READ,
        UC_HOOK_MEM_WRITE,
        UcError,
    )
    from unicorn.x86_const import (
        UC_X86_REG_RAX,
        UC_X86_REG_RBX,
        UC_X86_REG_RCX,
        UC_X86_REG_RDX,
        UC_X86_REG_RSI,
        UC_X86_REG_RDI,
        UC_X86_REG_RBP,
        UC_X86_REG_RSP,
        UC_X86_REG_R8,
        UC_X86_REG_R9,
        UC_X86_REG_RIP,
        UC_X86_REG_GS_BASE,
        UC_X86_INS_IN,
        UC_X86_INS_OUT,
        UC_X86_INS_CPUID,
    )
    HAS_UNICORN = True
except ImportError:
    HAS_UNICORN = False

# x86-64 ELF relocation types
R_X86_64_64 = 1
R_X86_64_PC32 = 2
R_X86_64_PLT32 = 4
R_X86_64_32 = 10
R_X86_64_32S = 11

# External kernel data symbols referenced by relocations in legacy modules
DATA_EXTERNS = {
    "kmalloc_caches",
    "__num_online_cpus",
    "__per_cpu_offset",
    "cpu_info",
    "page_offset_base",
    "phys_base",
    "vmemmap_base",
    "random_kmalloc_seed",
    "hugetlb_optimize_vmemmap_key",
    "__this_module",
    "__ref_stack_chk_guard",
    "validate_usercopy_range",
}

HW_MNEMONICS = {
    "in",
    "out",
    "rdmsr",
    "wrmsr",
    "cpuid",
    "rdtsc",
    "rdtscp",
    "ud2",
    "mfence",
    "sfence",
    "lfence",
}

LOCK_OR_PRIV_PREFIXES = (
    "capable",
    "ns_capable",
    "mutex_",
    "spin_",
    "raw_spin_",
    "down_",
    "up_",
    "kref_",
    "atomic",
    "pci_",
    "acpi_",
    "ec_read",
    "ec_write",
    "i2c_",
    "smbus",
    "rdmsr_safe",
    "wrmsr_safe",
    "smp_call_function",
    "msleep",
    "usleep",
    "udelay",
    "ndelay",
    "schedule",
    "cond_resched",
    "remap_pfn_range",
)


# ---------------------------------------------------------------------------
# Pure-stdlib ELF64 ET_REL header sanity check (used even without pyelftools)
# ---------------------------------------------------------------------------
def parse_elf64_header_stdlib(data: bytes) -> dict:
    if len(data) < 64 or data[:4] != b"\x7fELF":
        raise ValueError("not an ELF file")
    ei_class, ei_data = data[4], data[5]
    if ei_class != 2 or ei_data != 1:
        raise ValueError("expected 64-bit little-endian ELF")
    e_type, e_machine = struct.unpack_from("<HH", data, 16)
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 58)
    if e_type != 1 or e_machine != 62:
        raise ValueError("expected ET_REL EM_X86_64 object")
    sections = []
    if e_shoff and e_shnum and e_shentsize >= 64:
        shstr_off = e_shoff + e_shstrndx * e_shentsize
        str_file_off, str_size = struct.unpack_from("<QQ", data, shstr_off + 24)
        shstr = data[str_file_off:str_file_off + str_size]
        for i in range(e_shnum):
            base = e_shoff + i * e_shentsize
            sh_name, sh_type, sh_flags, _, sh_offset, sh_size = struct.unpack_from(
                "<IIQQQQ", data, base
            )
            end = shstr.find(b"\x00", sh_name)
            name = shstr[sh_name:end].decode("utf-8", "replace") if end != -1 else ""
            sections.append(
                {
                    "index": i,
                    "name": name,
                    "type": sh_type,
                    "flags": sh_flags,
                    "offset": sh_offset,
                    "size": sh_size,
                }
            )
    return {
        "e_type": e_type,
        "e_machine": e_machine,
        "shnum": e_shnum,
        "sections": sections,
        "sha256": hashlib.sha256(data).hexdigest(),
        "bytes": len(data),
    }


# ---------------------------------------------------------------------------
# Modversions parser (handles both 64B fixed and Ubuntu 6.2 variable-length)
# ---------------------------------------------------------------------------
def parse_modversions(elf) -> dict:
    vsec = elf.get_section_by_name("__versions")
    if vsec is None:
        return {"present": False, "format": "none", "count": 0, "entries": []}
    raw = vsec.data()
    entries = []
    fmt = "fixed_64b"
    if len(raw) % 64 == 0 and len(raw) >= 64 and raw[4:8] == b"\x00\x00\x00\x00":
        for off in range(0, len(raw), 64):
            crc = struct.unpack_from("<Q", raw, off)[0]
            nm = raw[off + 8:off + 64].split(b"\x00", 1)[0].decode("utf-8", "replace")
            if nm:
                entries.append({"symbol": nm, "crc": f"0x{crc:08x}"})
    else:
        fmt = "varlen_packed_u32_len_crc"
        pos = 0
        while pos + 8 <= len(raw):
            rec_len, crc = struct.unpack_from("<II", raw, pos)
            if rec_len < 8 or pos + rec_len > len(raw):
                break
            nm = raw[pos + 8:pos + rec_len].split(b"\x00", 1)[0].decode("utf-8", "replace")
            if nm:
                entries.append({"symbol": nm, "crc": f"0x{crc:08x}"})
            pos += rec_len
    ext_names = elf.get_section_by_name("__version_ext_names") is not None
    ext_crcs = elf.get_section_by_name("__version_ext_crcs") is not None
    return {
        "present": True,
        "format": fmt,
        "section_bytes": len(raw),
        "count": len(entries),
        "has_ext_sections": ext_names and ext_crcs,
        "entries": entries,
    }


# ---------------------------------------------------------------------------
# Deep Static ELF + DWARF + Relocation + Capstone Inspector
# ---------------------------------------------------------------------------
def inspect_ko_static(data: bytes, filename: str) -> dict:
    if not (HAS_PYELFTOOLS and HAS_CAPSTONE):
        raise RuntimeError("pyelftools and capstone are required for inspect_ko_static")
    elf = ELFFile(io.BytesIO(data))
    if elf["e_type"] != "ET_REL" or elf["e_machine"] != "EM_X86_64" or not elf.little_endian:
        raise ValueError(f"{filename}: expected little-endian x86-64 ET_REL")

    modinfo = {}
    msec = elf.get_section_by_name(".modinfo")
    if msec is not None:
        for item in msec.data().split(b"\x00"):
            if b"=" in item:
                k, v = item.decode("utf-8", "replace").split("=", 1)
                modinfo.setdefault(k, []).append(v.strip())

    # Collect relocations by target section index
    relocs_by_sec = {}
    for sec in elf.iter_sections():
        if not isinstance(sec, RelocationSection):
            continue
        symtab = elf.get_section(sec["sh_link"])
        tidx = sec["sh_info"]
        lst = []
        for r in sec.iter_relocations():
            sym = symtab.get_symbol(r["r_info_sym"])
            sname = sym.name
            if not sname and isinstance(sym["st_shndx"], int):
                sname = elf.get_section(sym["st_shndx"]).name
            lst.append(
                {
                    "offset": r["r_offset"],
                    "type": r["r_info_type"],
                    "symbol": sname,
                    "addend": r["r_addend"] if r.is_RELA() else 0,
                }
            )
        relocs_by_sec[tidx] = lst

    # String sections
    str_secs = {}
    for sec in elf.iter_sections():
        if sec.name.startswith(".rodata.str"):
            str_secs[sec.name] = sec.data()

    def resolve_str(sname: str, addend: int):
        raw = str_secs.get(sname)
        if raw is not None and 0 <= addend < len(raw):
            end = raw.find(b"\x00", addend)
            if end == -1:
                end = len(raw)
            return raw[addend:end].decode("utf-8", "replace")
        return None

    # DWARF provenance, struct member layouts, and subprogram declaration lines
    dwarf_producers = []
    dwarf_lines = {}
    dwarf_structs = {}
    wanted_structs = {
        "file": {"private_data"},
        "vm_area_struct": {"vm_ops", "vm_private_data", "vm_flags"},
        "vm_fault": {"page"},
        "file_operations": {
            "read",
            "write",
            "unlocked_ioctl",
            "compat_ioctl",
            "mmap",
            "open",
            "release",
        },
        "cpuinfo_x86": {"cpu_core_id", "topo"},
        "cpuinfo_topology": {"core_id"},
        "_MY_REQUEST": {"cmd", "user_id", "data0", "data1", "data2", "data3", "data4"},
        "mmap_info": {"data"},
    }
    if elf.has_dwarf_info():
        di = elf.get_dwarf_info()
        for cu in di.iter_CUs():
            top = cu.get_top_DIE()
            prod = top.attributes.get("DW_AT_producer")
            cname = top.attributes.get("DW_AT_name")
            if prod and cname:
                p_str = prod.value.decode("utf-8", "replace") if isinstance(prod.value, bytes) else str(prod.value)
                c_str = cname.value.decode("utf-8", "replace") if isinstance(cname.value, bytes) else str(cname.value)
                dwarf_producers.append({"cu": Path(c_str).name, "producer_head": p_str[:96]})
            for die in cu.iter_DIEs():
                if die.tag == "DW_TAG_subprogram":
                    nattr = die.attributes.get("DW_AT_name")
                    lattr = die.attributes.get("DW_AT_decl_line")
                    if nattr and lattr:
                        nm = nattr.value.decode("utf-8", "replace") if isinstance(nattr.value, bytes) else str(nattr.value)
                        dwarf_lines[nm] = int(lattr.value)
                elif die.tag == "DW_TAG_structure_type":
                    nattr = die.attributes.get("DW_AT_name")
                    if not nattr:
                        continue
                    sname = nattr.value.decode("utf-8", "replace") if isinstance(nattr.value, bytes) else str(nattr.value)
                    if sname not in wanted_structs:
                        continue
                    for ch in die.iter_children():
                        mn = ch.attributes.get("DW_AT_name")
                        mloc = ch.attributes.get("DW_AT_data_member_location")
                        if not mn or not mloc or not isinstance(mloc.value, int):
                            continue
                        mname = mn.value.decode("utf-8", "replace") if isinstance(mn.value, bytes) else str(mn.value)
                        if mname in wanted_structs[sname]:
                            dwarf_structs.setdefault(sname, {})[mname] = int(mloc.value)

    symtab = elf.get_section_by_name(".symtab")
    if symtab is None:
        raise ValueError(f"{filename}: missing .symtab")

    undef_symbols = []
    object_symbols = []
    all_func_symbols = []
    by_span = {}

    for sym in symtab.iter_symbols():
        st_type = sym["st_info"]["type"]
        st_bind = sym["st_info"]["bind"]
        shndx = sym["st_shndx"]
        if shndx == "SHN_UNDEF" and sym.name:
            undef_symbols.append(sym.name)
        elif st_type == "STT_FUNC" and isinstance(shndx, int):
            sec = elf.get_section(shndx)
            rec = {
                "name": sym.name,
                "section": sec.name,
                "sec_idx": shndx,
                "offset": sym["st_value"],
                "size": sym["st_size"],
                "bind": st_bind,
            }
            all_func_symbols.append(rec)
            by_span.setdefault((sec.name, sym["st_value"], sym["st_size"]), []).append(rec)
        elif st_type == "STT_OBJECT" and isinstance(shndx, int) and sym.name:
            sec = elf.get_section(shndx)
            object_symbols.append(
                {
                    "name": sym.name,
                    "section": sec.name,
                    "sec_idx": shndx,
                    "offset": sym["st_value"],
                    "size": sym["st_size"],
                    "bind": st_bind,
                }
            )

    # Disassemble EVERY non-__pfx_ STT_FUNC completely
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    functions = {}
    prefix_symbol_count = 0
    for (sec_name, off, sz), syms in sorted(by_span.items()):
        names = [x["name"] for x in syms]
        non_pfx = [n for n in names if not n.startswith("__pfx_")]
        if not non_pfx:
            prefix_symbol_count += len(names)
            continue
        primary = next((n for n in non_pfx if n not in ("init_module", "cleanup_module")), non_pfx[0])
        sec_idx = syms[0]["sec_idx"]
        sec = elf.get_section(sec_idx)
        code = sec.data()[off:off + sz]
        if len(code) != sz:
            raise ValueError(f"{filename}:{primary}: truncated section slice")
        sec_relocs = relocs_by_sec.get(sec_idx, [])
        insns = []
        hw_ops = []
        callees = []
        strings = []
        ubsan_checks = 0
        decoded_bytes = 0
        for pc, length, mnem, op_str in cs.disasm_lite(code, off):
            decoded_bytes += length
            r_here = [r for r in sec_relocs if pc <= r["offset"] < pc + length]
            for r in r_here:
                sval = resolve_str(r["symbol"], r["addend"])
                if sval is not None:
                    strings.append(sval)
                if mnem in ("call", "jmp"):
                    callee = r["symbol"]
                    if callee == "__ubsan_handle_out_of_bounds":
                        ubsan_checks += 1
                    callees.append(callee)
            if mnem in HW_MNEMONICS or mnem.startswith("lock"):
                hw_ops.append(f"+0x{pc - off:x}:{mnem} {op_str}".strip())
            insns.append(
                {
                    "offset": pc,
                    "rel_offset": pc - off,
                    "size": length,
                    "mnemonic": mnem,
                    "operands": op_str,
                    "relocs": [
                        {
                            "symbol": r["symbol"],
                            "type": r["type"],
                            "addend": r["addend"],
                        }
                        for r in r_here
                    ],
                }
            )
        if decoded_bytes != sz:
            raise ValueError(f"{filename}:{primary}: incomplete capstone decode ({decoded_bytes} != {sz})")
        functions[primary] = {
            "name": primary,
            "aliases": [n for n in non_pfx if n != primary],
            "section": sec_name,
            "offset": off,
            "size": sz,
            "bind": syms[0]["bind"],
            "dwarf_line": dwarf_lines.get(primary),
            "code_sha256": hashlib.sha256(code).hexdigest(),
            "insn_count": len(insns),
            "hw_ops": hw_ops,
            "callees": sorted(set(callees)),
            "strings": strings,
            "ubsan_checks": ubsan_checks,
            "insns": insns,
        }

    # Inspect fops object (confirm unlocked_ioctl and compat_ioctl are NULL)
    fops_info = {"present": False}
    fops_objs = [o for o in object_symbols if o["name"] == "fops"]
    if len(fops_objs) == 1:
        fo = fops_objs[0]
        fsec = elf.get_section(fo["sec_idx"])
        fraw = fsec.data()[fo["offset"]:fo["offset"] + fo["size"]]
        frelocs = [
            {
                "object_offset": r["offset"] - fo["offset"],
                "type": r["type"],
                "symbol": r["symbol"],
                "addend": r["addend"],
            }
            for r in relocs_by_sec.get(fo["sec_idx"], [])
            if fo["offset"] <= r["offset"] < fo["offset"] + fo["size"]
        ]
        # Resolve addends into .text function names where possible
        fn_by_sec_off = {(f["section"], f["offset"]): name for name, f in functions.items()}
        for fr in frelocs:
            fr["resolved_target"] = fn_by_sec_off.get((fr["symbol"], fr["addend"]), fr["symbol"])
        fops_members = dwarf_structs.get("file_operations", {})
        ioctl_slots = {}
        for slot in ("unlocked_ioctl", "compat_ioctl"):
            if slot in fops_members:
                moff = fops_members[slot]
                slot_bytes = fraw[moff:moff + 8]
                slot_rels = [r for r in frelocs if moff - 7 <= r["object_offset"] < moff + 8]
                ioctl_slots[slot] = {
                    "offset": moff,
                    "is_null": (slot_bytes == b"\x00" * 8) and (len(slot_rels) == 0),
                }
        fops_info = {
            "present": True,
            "section": fo["section"],
            "offset": fo["offset"],
            "size": fo["size"],
            "relocations": frelocs,
            "ioctl_slots": ioctl_slots,
        }

    # Inspect vm_ops object
    vm_ops_info = {"present": False}
    vm_objs = [o for o in object_symbols if o["name"] == "vm_ops"]
    if len(vm_objs) == 1:
        vo = vm_objs[0]
        vrelocs = [
            {
                "object_offset": r["offset"] - vo["offset"],
                "type": r["type"],
                "symbol": r["symbol"],
                "addend": r["addend"],
            }
            for r in relocs_by_sec.get(vo["sec_idx"], [])
            if vo["offset"] <= r["offset"] < vo["offset"] + vo["size"]
        ]
        fn_by_sec_off = {(f["section"], f["offset"]): name for name, f in functions.items()}
        for vr in vrelocs:
            vr["resolved_target"] = fn_by_sec_off.get((vr["symbol"], vr["addend"]), vr["symbol"])
        vm_ops_info = {
            "present": True,
            "section": vo["section"],
            "offset": vo["offset"],
            "size": vo["size"],
            "relocations": vrelocs,
        }

    # Security & kernel-surface section checks
    sec_names = {s.name for s in elf.iter_sections() if s.name}
    ksymtab_secs = sorted(n for n in sec_names if "ksymtab" in n)
    extable_secs = sorted(n for n in sec_names if "ex_table" in n or "extable" in n)
    smp_locks_sec = elf.get_section_by_name(".smp_locks")
    smp_lock_sites = []
    if smp_locks_sec is not None:
        sidx = next(i for i, s in enumerate(elf.iter_sections()) if s.name == ".smp_locks")
        for r in relocs_by_sec.get(sidx, []):
            target_fn = None
            for fn_name, fn in functions.items():
                if fn["section"] == r["symbol"] and fn["offset"] <= r["addend"] < fn["offset"] + fn["size"]:
                    target_fn = fn_name
                    break
            smp_lock_sites.append({"section": r["symbol"], "offset": r["addend"], "function": target_fn})

    undef_sorted = sorted(set(undef_symbols))
    security_imports = [
        sym for sym in undef_sorted if any(sym.startswith(p) for p in LOCK_OR_PRIV_PREFIXES)
    ]

    return {
        "filename": filename,
        "bytes": len(data),
        "sha256": hashlib.sha256(data).hexdigest(),
        "modinfo": {k: v[0] if len(v) == 1 else v for k, v in modinfo.items()},
        "modversions": parse_modversions(elf),
        "dwarf_producers": dwarf_producers,
        "dwarf_structs": dwarf_structs,
        "stt_func_total": len(all_func_symbols),
        "prefix_symbol_count": prefix_symbol_count,
        "unique_function_count": len(functions),
        "object_count": len(object_symbols),
        "undef_symbols": undef_sorted,
        "security_or_bus_kernel_imports": security_imports,
        "ksymtab_sections": ksymtab_secs,
        "extable_sections": extable_secs,
        "smp_lock_sites": smp_lock_sites,
        "fops": fops_info,
        "vm_ops": vm_ops_info,
        "objects": sorted(object_symbols, key=lambda o: (o["section"], o["offset"], o["name"])),
        "functions": functions,
    }


# ---------------------------------------------------------------------------
# Unicorn x86-64 ET_REL Relocation-Linking Sandbox Emulator
# ---------------------------------------------------------------------------
class KoUnicornSandbox:
    """Relocates an x86-64 ET_REL .ko into synthetic Unicorn memory and executes
    selected routines against mocked kernel helpers without ever touching hardware."""

    SEC_BASE = 0x00100000
    STUB_BASE = 0x00400000
    DATA_BASE = 0x00420000
    GS_BASE = 0x00500000
    HEAP_BASE = 0x00600000
    IOREMAP_PAGE = 0x00700000  # 1 mapped page; +0x1000 intentionally unmapped!
    STACK_BASE = 0x00800000
    SENTINEL = 0x0080FFF0

    def __init__(self, ko_bytes: bytes):
        if not (HAS_PYELFTOOLS and HAS_UNICORN):
            raise RuntimeError("pyelftools and unicorn are required for KoUnicornSandbox")
        self.elf = ELFFile(io.BytesIO(ko_bytes))
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)
        self.sec_addrs = {}
        self.sym_addrs = {}
        self.stub_by_addr = {}
        self.addr_by_name = {}
        self.name_by_addr = {}

        # Map synthetic regions (all < 0x01000000 so R_X86_64_32S/32/PC32 fit)
        self.uc.mem_map(self.SEC_BASE, 0x00200000, UC_PROT_ALL)
        self.uc.mem_map(self.STUB_BASE, 0x00010000, UC_PROT_ALL)
        self.uc.mem_map(self.DATA_BASE, 0x000E0000, UC_PROT_ALL)
        self.uc.mem_map(self.GS_BASE, 0x00010000, UC_PROT_ALL)
        self.uc.mem_map(self.HEAP_BASE, 0x00040000, UC_PROT_ALL)
        self.uc.mem_map(self.IOREMAP_PAGE, 0x00001000, UC_PROT_ALL)
        self.uc.mem_map(self.STACK_BASE, 0x00010000, UC_PROT_ALL)

        self.uc.reg_write(UC_X86_REG_GS_BASE, self.GS_BASE)
        self.uc.mem_write(self.GS_BASE + 0x28, struct.pack("<Q", 0xCAFEBABEDEADBEEF))

        cursor = self.SEC_BASE
        for idx, sec in enumerate(self.elf.iter_sections()):
            if (sec["sh_flags"] & 2) and sec["sh_size"] > 0:
                align = max(sec["sh_addralign"], 16)
                cursor = (cursor + align - 1) & ~(align - 1)
                self.sec_addrs[idx] = cursor
                if sec["sh_type"] != "SHT_NOBITS":
                    self.uc.mem_write(cursor, sec.data())
                cursor += sec["sh_size"]

        symtab = self.elf.get_section_by_name(".symtab")
        stub_cursor = self.STUB_BASE
        data_cursor = self.DATA_BASE
        symbols = list(symtab.iter_symbols())
        for sidx, sym in enumerate(symbols):
            shndx = sym["st_shndx"]
            name = sym.name
            if shndx == "SHN_UNDEF":
                if not name:
                    self.sym_addrs[sidx] = 0
                elif name == "__ref_stack_chk_guard":
                    # Linux 6.17 uses gs:[__ref_stack_chk_guard] as a GS-relative offset
                    self.sym_addrs[sidx] = 0x28
                    self.addr_by_name[name] = 0x28
                elif name in DATA_EXTERNS:
                    if name == "cpu_info":
                        addr = self.DATA_BASE + 0x20000
                    elif name == "__per_cpu_offset":
                        addr = self.DATA_BASE + 0x10000
                    elif name == "kmalloc_caches":
                        addr = self.DATA_BASE + 0x08000
                    else:
                        addr = data_cursor
                        data_cursor += 0x100
                    self.sym_addrs[sidx] = addr
                    self.addr_by_name[name] = addr
                else:
                    addr = stub_cursor
                    stub_cursor += 16
                    self.uc.mem_write(addr, b"\xC3")  # RET
                    self.sym_addrs[sidx] = addr
                    self.stub_by_addr[addr] = name
                    self.addr_by_name[name] = addr
            elif isinstance(shndx, int) and shndx in self.sec_addrs:
                addr = self.sec_addrs[shndx] + sym["st_value"]
                self.sym_addrs[sidx] = addr
                if name and not name.startswith("__pfx_"):
                    self.addr_by_name[name] = addr
                    if name not in ("init_module", "cleanup_module"):
                        self.name_by_addr[addr] = name

        # Apply relocations to allocatable sections
        for sec in self.elf.iter_sections():
            if not isinstance(sec, RelocationSection):
                continue
            tidx = sec["sh_info"]
            if tidx not in self.sec_addrs:
                continue
            tbase = self.sec_addrs[tidx]
            for r in sec.iter_relocations():
                P = tbase + r["r_offset"]
                S = self.sym_addrs.get(r["r_info_sym"], 0)
                A = r["r_addend"] if r.is_RELA() else 0
                rtype = r["r_info_type"]
                if rtype == R_X86_64_64:
                    self.uc.mem_write(P, struct.pack("<Q", (S + A) & 0xFFFFFFFFFFFFFFFF))
                elif rtype in (R_X86_64_PC32, R_X86_64_PLT32):
                    self.uc.mem_write(P, struct.pack("<i", S + A - P))
                elif rtype == R_X86_64_32:
                    self.uc.mem_write(P, struct.pack("<I", (S + A) & 0xFFFFFFFF))
                elif rtype == R_X86_64_32S:
                    self.uc.mem_write(P, struct.pack("<i", S + A))

        self.uc.mem_write(self.SENTINEL, b"\x90\x90")
        self.events = []
        self.io_in_handler = lambda port, size: 0
        self.kthread_retval = 0x00630000
        self.ioremap_retval = self.IOREMAP_PAGE
        self.msr_values = {}
        self.cpuid_handler = lambda eax, ecx: (
            0x11111111,
            0x22222222,
            0x33330000 | (ecx & 0xFFFF),
            0x44444444,
        )
        self.rdtsc_value = 0x123456789ABCDEF0
        self.cdev_add_retval = 0
        self.copy_to_user_retval = 0

        self.uc.hook_add(UC_HOOK_CODE, self._on_code)
        self.uc.hook_add(UC_HOOK_INSN, self._on_in, None, 1, 0, UC_X86_INS_IN)
        self.uc.hook_add(UC_HOOK_INSN, self._on_out, None, 1, 0, UC_X86_INS_OUT)
        self.uc.hook_add(UC_HOOK_INSN, self._on_cpuid, None, 1, 0, UC_X86_INS_CPUID)

    def read_cstr(self, addr: int):
        if addr == 0:
            return None
        try:
            raw = bytes(self.uc.mem_read(addr, 128))
            return raw.split(b"\x00", 1)[0].decode("utf-8", "replace")
        except Exception:
            return None

    def _on_code(self, uc, address, size, user_data):
        if address == self.SENTINEL:
            uc.emu_stop()
            return
        if size == 2:
            raw = bytes(uc.mem_read(address, 2))
            if raw == b"\x0f\x32":  # rdmsr
                rcx = uc.reg_read(UC_X86_REG_RCX)
                rbx = uc.reg_read(UC_X86_REG_RBX)
                rsi = uc.reg_read(UC_X86_REG_RSI)
                val = self.msr_values.get(rcx & 0xFFFFFFFF, 0xAABBCCDD11223344)
                uc.reg_write(UC_X86_REG_RAX, val & 0xFFFFFFFF)
                uc.reg_write(UC_X86_REG_RDX, (val >> 32) & 0xFFFFFFFF)
                self.events.append(("rdmsr", rcx, rbx, rsi, val & 0xFFFFFFFF, (val >> 32) & 0xFFFFFFFF))
                uc.reg_write(UC_X86_REG_RIP, address + 2)
                return
            if raw == b"\x0f\x30":  # wrmsr
                rcx = uc.reg_read(UC_X86_REG_RCX)
                rax = uc.reg_read(UC_X86_REG_RAX)
                rdx = uc.reg_read(UC_X86_REG_RDX)
                self.events.append(("wrmsr", rcx, rax & 0xFFFFFFFF, rdx & 0xFFFFFFFF))
                uc.reg_write(UC_X86_REG_RIP, address + 2)
                return
            if raw == b"\x0f\x31":  # rdtsc
                self.events.append(("rdtsc", self.rdtsc_value))
                uc.reg_write(UC_X86_REG_RAX, self.rdtsc_value & 0xFFFFFFFF)
                uc.reg_write(UC_X86_REG_RDX, (self.rdtsc_value >> 32) & 0xFFFFFFFF)
                uc.reg_write(UC_X86_REG_RIP, address + 2)
                return
        name = self.stub_by_addr.get(address)
        if not name:
            return
        rdi = uc.reg_read(UC_X86_REG_RDI)
        rsi = uc.reg_read(UC_X86_REG_RSI)
        rdx = uc.reg_read(UC_X86_REG_RDX)
        rcx = uc.reg_read(UC_X86_REG_RCX)
        if name in ("__fentry__", "__x86_return_thunk"):
            return
        if name in ("kthread_create_on_node", "kthread_create_on_cpu"):
            wname = self.name_by_addr.get(rdi, f"0x{rdi:x}")
            tname = self.read_cstr(rcx)
            self.events.append((name, wname, rsi, rdx & 0xFFFFFFFF, tname))
            uc.reg_write(UC_X86_REG_RAX, self.kthread_retval & 0xFFFFFFFFFFFFFFFF)
        elif name == "wake_up_process":
            self.events.append(("wake_up_process", rdi))
            uc.reg_write(UC_X86_REG_RAX, 1)
        elif name == "ioremap":
            self.events.append(("ioremap", rdi, rsi))
            uc.reg_write(UC_X86_REG_RAX, self.ioremap_retval)
        elif name == "iounmap":
            self.events.append(("iounmap", rdi))
        elif name == "_printk":
            self.events.append(("printk", self.read_cstr(rdi), rsi, rdx))
            uc.reg_write(UC_X86_REG_RAX, 0)
        elif name == "__ubsan_handle_out_of_bounds":
            self.events.append(("ubsan_oob", rsi))
        elif name == "cdev_add":
            self.events.append(("cdev_add", rdi, rsi, rdx))
            uc.reg_write(UC_X86_REG_RAX, self.cdev_add_retval & 0xFFFFFFFFFFFFFFFF)
        elif name in ("__class_create", "class_create", "device_create"):
            self.events.append((name, rdi, rsi, rdx))
            uc.reg_write(UC_X86_REG_RAX, 0x00631000)
        elif name == "_copy_to_user":
            self.events.append(("_copy_to_user", rdi, rsi, rdx))
            uc.reg_write(UC_X86_REG_RAX, self.copy_to_user_retval)
        else:
            self.events.append((name, rdi, rsi, rdx, rcx))
            uc.reg_write(UC_X86_REG_RAX, 0)

    def _on_in(self, uc, port, size, user_data):
        val = self.io_in_handler(port, size)
        self.events.append(("in", port, size, val))
        return val

    def _on_out(self, uc, port, size, value, user_data):
        self.events.append(("out", port, size, value))

    def _on_cpuid(self, uc, user_data):
        eax = uc.reg_read(UC_X86_REG_RAX) & 0xFFFFFFFF
        ecx = uc.reg_read(UC_X86_REG_RCX) & 0xFFFFFFFF
        self.events.append(("cpuid", eax, ecx))
        a, b, c, d = self.cpuid_handler(eax, ecx)
        uc.reg_write(UC_X86_REG_RAX, a)
        uc.reg_write(UC_X86_REG_RBX, b)
        uc.reg_write(UC_X86_REG_RCX, c)
        uc.reg_write(UC_X86_REG_RDX, d)
        return True

    def call(self, fn_name: str, args=(), max_insns: int = 6000, init_rcx=None) -> dict:
        self.events = []
        rsp = self.STACK_BASE + 0xE000
        self.uc.mem_write(rsp, struct.pack("<Q", self.SENTINEL))
        self.uc.reg_write(UC_X86_REG_RSP, rsp)
        self.uc.reg_write(UC_X86_REG_RBP, rsp)
        regs = (
            UC_X86_REG_RDI,
            UC_X86_REG_RSI,
            UC_X86_REG_RDX,
            UC_X86_REG_RCX,
            UC_X86_REG_R8,
            UC_X86_REG_R9,
        )
        for reg, val in zip(regs, args):
            self.uc.reg_write(reg, val & 0xFFFFFFFFFFFFFFFF)
        if init_rcx is not None:
            self.uc.reg_write(UC_X86_REG_RCX, init_rcx)
        entry = self.addr_by_name[fn_name]
        stopped_by_limit = False
        try:
            self.uc.emu_start(entry, self.SENTINEL, count=max_insns)
            if self.uc.reg_read(UC_X86_REG_RIP) != self.SENTINEL:
                stopped_by_limit = True
        except UcError as exc:
            return {
                "error": str(exc),
                "events": list(self.events),
                "stopped_by_limit": stopped_by_limit,
            }
        return {
            "rax": self.uc.reg_read(UC_X86_REG_RAX),
            "events": list(self.events),
            "stopped_by_limit": stopped_by_limit,
        }


def run_ko_emulation_suite(ko_bytes: bytes, static_info: dict) -> dict:
    """Execute dynamic Unicorn behavioral probes against one .ko module."""
    emu = KoUnicornSandbox(ko_bytes)
    req_addr = emu.HEAP_BASE + 0x0000
    mbox_addr = emu.HEAP_BASE + 0x1000
    out = {}

    if "user_request" in emu.addr_by_name:
        emu.uc.mem_write(emu.addr_by_name["user_request"], struct.pack("<Q", req_addr))
    if "p_data_addr" in emu.addr_by_name:
        emu.uc.mem_write(emu.addr_by_name["p_data_addr"], struct.pack("<Q", mbox_addr))

    # 1. Exhaustive parse_user_request opcode sweep (0x00..0x1f + 0xff + 0xffffffff)
    if "parse_user_request" in emu.addr_by_name:
        dispatch = {}
        for cmd in list(range(0x00, 0x20)) + [0xFF, 0xFFFFFFFF]:
            req = struct.pack("<12Q", cmd, 0, 0x100, 0x05, 0x200, 0x07, 0, 0, 0, 0, 0, 0)
            emu.uc.mem_write(req_addr, req)
            emu.kthread_retval = 0x00630000
            res = emu.call("parse_user_request", (0,))
            kt = [e for e in res["events"] if e[0].startswith("kthread_")]
            wk = [e for e in res["events"] if e[0] == "wake_up_process"]
            if kt:
                dispatch[f"0x{cmd:02x}"] = {
                    "api": kt[0][0],
                    "worker": kt[0][1],
                    "cpu_or_node": kt[0][3],
                    "thread_name": kt[0][4],
                    "woke_up": len(wk) > 0,
                }
            else:
                dispatch[f"0x{cmd:02x}"] = None
        out["dispatch_table"] = dispatch

        # Check ERR_PTR(-EINVAL) and ERR_PTR(-ENOMEM) handling on CPU-pinned & node opcodes
        err_handling = {}
        for cmd in (0x02, 0x03, 0x0C, 0x12, 0x13):
            req = struct.pack("<12Q", cmd, 0, 1, 2, 3, 4, 0, 0, 0, 0, 0, 0)
            emu.uc.mem_write(req_addr, req)
            emu.kthread_retval = (-22) & 0xFFFFFFFFFFFFFFFF  # ERR_PTR(-EINVAL)
            r_einval = emu.call("parse_user_request", (0,))
            emu.kthread_retval = (-12) & 0xFFFFFFFFFFFFFFFF  # ERR_PTR(-ENOMEM)
            r_enomem = emu.call("parse_user_request", (0,))
            err_handling[f"0x{cmd:02x}"] = {
                "wake_on_einval": any(e[0] == "wake_up_process" for e in r_einval["events"]),
                "wake_on_enomem": any(e[0] == "wake_up_process" for e in r_enomem["events"]),
            }
        out["kthread_err_ptr_handling"] = err_handling

    # 2. MMIO publication order, 64-bit split check, and page-crossing OOB check
    mmio_checks = {}
    if "mem_read32" in emu.addr_by_name and "mem_read64" in emu.addr_by_name:
        mbox_writes = []
        mmio_reads = []
        h_w = emu.uc.hook_add(
            UC_HOOK_MEM_WRITE,
            lambda u, t, a, s, v, d: mbox_writes.append((a - mbox_addr, s, v & 0xFFFFFFFFFFFFFFFF)),
            None,
            mbox_addr,
            mbox_addr + 0x100,
        )
        h_r = emu.uc.hook_add(
            UC_HOOK_MEM_READ,
            lambda u, t, a, s, v, d: mmio_reads.append((a - emu.IOREMAP_PAGE, s)),
            None,
            emu.IOREMAP_PAGE,
            emu.IOREMAP_PAGE + 0xFFF,
        )
        emu.uc.mem_write(emu.IOREMAP_PAGE + 0x00, struct.pack("<Q", 0xCAFEBABE87654321))
        emu.uc.mem_write(emu.IOREMAP_PAGE + 0x10, struct.pack("<Q", 0xDEADBEEF12345678))

        # mem_read32 publication order
        mbox_writes.clear()
        mmio_reads.clear()
        emu.ioremap_retval = emu.IOREMAP_PAGE
        emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x0C, 0, 0x10000010, 0, 0, 0, 0, 0, 0, 0, 0, 0))
        r32 = emu.call("mem_read32", (req_addr,))
        ioremap_32 = [e for e in r32["events"] if e[0] == "ioremap"]
        mmio_checks["mem_read32"] = {
            "ioremap_args": [(hex(e[1]), e[2]) for e in ioremap_32],
            "printk_count": sum(1 for e in r32["events"] if e[0] == "printk"),
            "mbox_write_offsets": [off for off, _, _ in mbox_writes],
            "done_before_result_race": mbox_writes[:2] != [] and mbox_writes[0][0] == 0,
            "return_code": r32.get("rax"),
        }

        # mem_read64 single 64-bit vs split 2x32-bit
        mbox_writes.clear()
        mmio_reads.clear()
        emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x0A, 0, 0x10000010, 0, 0, 0, 0, 0, 0, 0, 0, 0))
        r64 = emu.call("mem_read64", (req_addr,))
        ioremap_64 = [e for e in r64["events"] if e[0] == "ioremap"]
        mmio_checks["mem_read64"] = {
            "ioremap_args": [(hex(e[1]), e[2]) for e in ioremap_64],
            "mmio_read_sizes": [sz for _, sz in mmio_reads],
            "split_32bit_reads": mmio_reads != [] and [sz for _, sz in mmio_reads] == [4, 4],
            "atomic_64bit_read": [sz for _, sz in mmio_reads] == [8],
            "mbox_write_offsets": [off for off, _, _ in mbox_writes],
            "return_code": r64.get("rax"),
        }

        # mem_read32 page-crossing at 0x10000FFE (2 bytes in page 0, 2 bytes in unmapped page 1)
        emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x0C, 0, 0x10000FFE, 0, 0, 0, 0, 0, 0, 0, 0, 0))
        r32_cross = emu.call("mem_read32", (req_addr,))
        mmio_checks["mem_read32_page_cross"] = {
            "unmapped_oob_fault": "error" in r32_cross,
            "error": r32_cross.get("error"),
            "ioremap_args": [(hex(e[1]), e[2]) for e in r32_cross["events"] if e[0] == "ioremap"],
        }

        # mem_write8 ioremap width (6.2 over-maps 4 B vs 6.8/6.17 0x1000)
        if "mem_write8" in emu.addr_by_name:
            emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x11, 0, 0x10000010, 0x5A, 0, 0, 0, 0, 0, 0, 0, 0))
            rw8 = emu.call("mem_write8", (req_addr,))
            mmio_checks["mem_write8"] = {
                "ioremap_args": [(hex(e[1]), e[2]) for e in rw8["events"] if e[0] == "ioremap"],
                "return_code": rw8.get("rax"),
            }

        emu.uc.hook_del(h_w)
        emu.uc.hook_del(h_r)
    out["mmio"] = mmio_checks

    # 3. EC polling infinite hang & banked EC trace
    ec_checks = {}
    if "wait_ec_free" in emu.addr_by_name:
        emu.io_in_handler = lambda p, s: 0x02 if p == 0x66 else 0xAA
        r_hang = emu.call("wait_ec_free", (), max_insns=6000)
        ec_checks["wait_ec_free_ibf_stuck"] = {
            "infinite_hang": r_hang["stopped_by_limit"],
            "port66_reads": sum(1 for e in r_hang["events"] if e[0] == "in" and e[1] == 0x66),
        }
    if "wait_obf" in emu.addr_by_name:
        emu.io_in_handler = lambda p, s: 0x00 if p == 0x66 else 0xAA
        r_obf_hang = emu.call("wait_obf", (), max_insns=6000)
        emu.io_in_handler = lambda p, s: 0xFF
        r_obf_ff = emu.call("wait_obf", (), max_insns=6000)
        ec_checks["wait_obf_zero_stuck"] = {
            "infinite_hang": r_obf_hang["stopped_by_limit"],
            "port66_reads": sum(1 for e in r_obf_hang["events"] if e[0] == "in" and e[1] == 0x66),
        }
        ec_checks["wait_obf_floating_ff"] = {
            "infinite_hang": r_obf_ff["stopped_by_limit"],
            "fake_valid_byte": r_obf_ff.get("rax", 0) & 0xFF,
        }
    if "Read_ECRAM_BYTE" in emu.addr_by_name and "Write_ECRAM_BYTE" in emu.addr_by_name:
        emu.io_in_handler = lambda p, s: 0x01 if p == 0x66 else 0x5A
        emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x16, 0, 0x34, 0x02, 0, 0, 0, 0, 0, 0, 0, 0))
        r_ecr = emu.call("Read_ECRAM_BYTE", (req_addr,))
        _, val_ecr = struct.unpack("<QQ", bytes(emu.uc.mem_read(mbox_addr, 16)))
        emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x17, 0, 0x34, 0x02, 0x7E, 0, 0, 0, 0, 0, 0, 0))
        r_ecw = emu.call("Write_ECRAM_BYTE", (req_addr,))
        ec_checks["banked_ec_trace"] = {
            "read_byte_val": val_ecr,
            "read_out_seq": [(hex(e[1]), hex(e[3])) for e in r_ecr["events"] if e[0] == "out"],
            "write_out_seq": [(hex(e[1]), hex(e[3])) for e in r_ecw["events"] if e[0] == "out"],
        }
    out["ec"] = ec_checks

    # 4. PCI conventional & extended ECAM bugs
    pci_checks = {}
    if "rdpci_function" in emu.addr_by_name and "wrpci_function" in emu.addr_by_name:
        def intel_pci_in(port, size):
            if port == 0xCFC:
                for ev in reversed(emu.events):
                    if ev[0] == "out" and ev[1] == 0xCF8:
                        if ev[3] == 0x80000000:
                            return 0x12348086  # Intel VID
                        if ev[3] == 0x80000060:
                            return 0xF0000001  # PCIEXBAR=0xF0000000 | enable
                        break
            return 0xFFFFFFFF

        emu.io_in_handler = intel_pci_in
        emu.ioremap_retval = emu.IOREMAP_PAGE
        emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x08, 0, 1, 2, 3, 0x100, 0, 0, 0, 0, 0, 0))
        rp = emu.call("rdpci_function", (req_addr,))
        emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x09, 0, 1, 2, 3, 0x100, 0xABCD1234, 0, 0, 0, 0, 0))
        wp = emu.call("wrpci_function", (req_addr,))

        # Non-Intel/AMD wrpci_function extended path
        emu.io_in_handler = lambda port, size: 0x14D81022 if port == 0xCFC else 0xFFFFFFFF
        emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x09, 0, 1, 2, 3, 0x100, 0xABCD1234, 0, 0, 0, 0, 0))
        wp_amd = emu.call("wrpci_function", (req_addr,))

        pci_checks["rdpci_ext_intel_1_2_3_0x100"] = {
            "in_cfc_count": sum(1 for e in rp["events"] if e[0] == "in" and e[1] == 0xCFC),
            "ioremap_phys": [hex(e[1]) for e in rp["events"] if e[0] == "ioremap"],
            "expected_true_ecam": "0xf0113100",
        }
        pci_checks["wrpci_ext_intel_1_2_3_0x100"] = {
            "in_cfc_count": sum(1 for e in wp["events"] if e[0] == "in" and e[1] == 0xCFC),
            "ioremap_phys": [hex(e[1]) for e in wp["events"] if e[0] == "ioremap"],
            "expected_true_ecam": "0xf0113100",
        }
        pci_checks["wrpci_ext_amd_1_2_3_0x100"] = {
            "ioremap_phys": [hex(e[1]) for e in wp_amd["events"] if e[0] == "ioremap"],
            "expected_true_ecam_0xe0000000": "0xe0113100",
        }
    out["pci"] = pci_checks

    # 5. MSR, AMD special 0x19, CPUID uninitialized ECX, RDTSC, CPU topology
    cpu_checks = {}
    if "amd_read_special_address32" in emu.addr_by_name:
        emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x19, 0, 0x12345678, 0, 0, 0, 0, 0, 0, 0, 0, 0))
        ra = emu.call("amd_read_special_address32", (req_addr,))
        msrs = [e for e in ra["events"] if e[0] == "rdmsr"]
        cpu_checks["amd_special_0x19"] = {
            "msr": hex(msrs[0][1]) if msrs else None,
            "rbx": hex(msrs[0][2]) if msrs else None,
            "rsi": msrs[0][3] if msrs else None,
            "return_code": ra.get("rax"),
        }
    if "RdCpuid_kernel" in emu.addr_by_name:
        emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x12, 0, 0x7, 0, 0, 0, 0, 0, 0, 0, 0, 0))
        rc = emu.call("RdCpuid_kernel", (req_addr,), init_rcx=0xBEEF)
        evs = [e for e in rc["events"] if e[0] == "cpuid"]
        cpu_checks["cpuid_uninit_ecx"] = {
            "eax_leaf": evs[0][1] if evs else None,
            "ecx_observed": hex(evs[0][2]) if evs else None,
            "stale_ecx_leaked": bool(evs and evs[0][2] == 0xBEEF),
        }
    if "my_processor_cores" in emu.addr_by_name and "__num_online_cpus" in emu.addr_by_name:
        emu.uc.mem_write(emu.addr_by_name["__num_online_cpus"], struct.pack("<I", 2))
        emu.uc.mem_write(emu.addr_by_name["__per_cpu_offset"], struct.pack("<QQ", 0, 0x1000))
        cbase = emu.addr_by_name["cpu_info"]
        # Determine core_id offset from DWARF or fallback
        c_structs = static_info.get("dwarf_structs", {})
        if "cpu_core_id" in c_structs.get("cpuinfo_x86", {}):
            coff = c_structs["cpuinfo_x86"]["cpu_core_id"]
            emu.uc.mem_write(cbase + coff, struct.pack("<H", 10))
            emu.uc.mem_write(cbase + 0x1000 + coff, struct.pack("<H", 11))
        else:
            coff = c_structs.get("cpuinfo_x86", {}).get("topo", 0xE0) + c_structs.get(
                "cpuinfo_topology", {}
            ).get("core_id", 0x14)
            emu.uc.mem_write(cbase + coff, struct.pack("<I", 10))
            emu.uc.mem_write(cbase + 0x1000 + coff, struct.pack("<I", 11))
        emu.uc.mem_write(req_addr, struct.pack("<12Q", 0x18, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0))
        rm = emu.call("my_processor_cores", (req_addr,))
        done, cnt, c0, c1 = struct.unpack("<QQII", bytes(emu.uc.mem_read(mbox_addr, 24)))
        cpu_checks["my_processor_cores"] = {
            "core_id_offset": hex(coff),
            "done": done,
            "count": cnt,
            "cores": [c0, c1],
            "return_code": rm.get("rax"),
        }
    out["cpu"] = cpu_checks

    # 6. File-ops hazards: write(len > 96) fallthrough & read(*off=1) 8x scaled offset
    fops_checks = {}
    if "write" in emu.addr_by_name and "parse_user_request" in emu.addr_by_name:
        emu.uc.mem_write(req_addr, b"\x00" * 96)
        emu.kthread_retval = 0x00630000
        rw_ov = emu.call("write", (emu.HEAP_BASE + 0x20000, emu.HEAP_BASE + 0x21000, 128, emu.HEAP_BASE + 0x22000))
        kt = [e for e in rw_ov["events"] if e[0].startswith("kthread_")]
        fops_checks["write_len_128_overflow_fallthrough"] = {
            "returned_len": rw_ov.get("rax"),
            "copy_overflow_called": any(e[0] == "__copy_overflow" for e in rw_ov["events"]),
            "still_dispatched_worker": kt[0][1] if kt else None,
        }
    if "read" in emu.addr_by_name:
        file_addr = emu.HEAP_BASE + 0x20000
        info_addr = emu.HEAP_BASE + 0x20400
        data_page = emu.HEAP_BASE + 0x21000
        off_ptr = emu.HEAP_BASE + 0x20800
        priv_off = static_info.get("dwarf_structs", {}).get("file", {}).get("private_data", 0xC8)
        emu.uc.mem_write(file_addr + priv_off, struct.pack("<Q", info_addr))
        emu.uc.mem_write(info_addr, struct.pack("<Q", data_page))
        emu.uc.mem_write(off_ptr, struct.pack("<Q", 1))
        if "num_users" in emu.addr_by_name:
            emu.uc.mem_write(emu.addr_by_name["num_users"], struct.pack("<I", 0))
        emu.copy_to_user_retval = 0
        rrd = emu.call("read", (file_addr, emu.HEAP_BASE + 0x22000, 16, off_ptr))
        ctu = [e for e in rrd["events"] if e[0] == "_copy_to_user"]
        fops_checks["read_scaled_offset_oob"] = {
            "returned_bytes": rrd.get("rax"),
            "copy_src_offset_from_page": (ctu[0][2] - data_page) if ctu else None,
            "scaled_by_8_bug": bool(ctu and (ctu[0][2] - data_page) == 8),
        }
    out["fops_runtime"] = fops_checks

    return out


# ---------------------------------------------------------------------------
# Hardened Clean-Room Port Inspector (strictly read-only on port/)
# ---------------------------------------------------------------------------
def inspect_port_hardening(port_dir: Path) -> dict:
    kmod_c = (port_dir / "kmod" / "octool_hwio.c").read_text(encoding="utf-8")
    bus_h = (port_dir / "kmod" / "octool_bus_access.h").read_text(encoding="utf-8")
    abi_h = (port_dir / "abi" / "octool_hwio_abi.h").read_text(encoding="utf-8")
    caps_h = (port_dir / "abi" / "octool_hwio_caps.h").read_text(encoding="utf-8")
    hal_c = (port_dir / "hal" / "octool_hwio.c").read_text(encoding="utf-8")

    # Parse OCTOOL_OP_* definitions
    opcodes = {}
    for m in re.finditer(r"#define\s+(OCTOOL_OP_\w+)\s+(0x[0-9a-fA-F]+)ULL", abi_h):
        opcodes[m.group(1)] = int(m.group(2), 16)

    checks = {
        "has_cap_sys_rawio_gate": "capable(CAP_SYS_RAWIO)" in kmod_c,
        "has_cap_sys_admin_default_gate": "capable(CAP_SYS_ADMIN)" in kmod_c,
        "has_kref_vma_lifetime": "kref_get(&ctx->ref)" in kmod_c and "kref_put(&ctx->ref" in kmod_c,
        "has_per_open_mutex": "mutex_lock(&ctx->lock)" in kmod_c,
        "has_smp_wmb_before_done": "smp_wmb();" in kmod_c and "WRITE_ONCE(mbox[OCTOOL_MBOX_DONE]" in kmod_c,
        "has_mmio_2page_bounds_guard": "2UL * PAGE_SIZE" in kmod_c and "mmio_map_bounds" in kmod_c,
        "has_atomic_readq_writeq": "readq(addr)" in kmod_c and "writeq(val, addr)" in kmod_c,
        "has_safe_msr_on_cpu": "rdmsr_safe_on_cpu" in kmod_c and "wrmsr_safe_on_cpu" in kmod_c,
        "has_cpu_online_validation": "cpu_online(cpu)" in kmod_c,
        "has_io_port_16bit_bounds": "0x10000ULL - 4" in kmod_c,
        "has_pci_core_and_4k_cfg_size": "pci_cfg_access_trylock" in bus_h and "pdev->cfg_size" in bus_h,
        "has_acpi_ec_and_bank_mutex": "DEFINE_MUTEX(octool_ec_lock)" in bus_h
        and "ec_read(" in bus_h
        and "ec_write(" in bus_h
        and "octool_ec_bank_access" in bus_h,
        "has_bounded_ec_poll_helper": "octool_ec_poll_status" in bus_h
        and "return -ENODEV;" in bus_h
        and "return -ETIMEDOUT;" in bus_h,
        "refuses_0x19_eopnotsupp": "OCTOOL_LEGACY_UNEXPOSED_AMD_SPECIAL" in kmod_c
        and "case OCTOOL_LEGACY_UNEXPOSED_AMD_SPECIAL:" in kmod_c
        and "-EOPNOTSUPP" in kmod_c,
        "has_readonly_caps_v1_ioctl": "OCTOOL_HWIO_GET_CAPS_V1" in kmod_c
        and "OCTOOL_HWIO_GET_CAPS_V1" in caps_h
        and "return -ENOTTY;" in kmod_c,
        "has_vma_dontdump_dontexpand": "VM_DONTDUMP | VM_DONTEXPAND" in kmod_c,
        "no_kthread_create_on_cpu": "kthread_create_on_cpu(" not in kmod_c.split("/*")[0]
        and re.search(r"^\s*[^/*]*\bkthread_create_on_cpu\s*\(", kmod_c, re.M) is None,
        "no_hardcoded_mmio_init_probe": "0xfed80000" not in kmod_c.lower()
        and "0xfedc0020" not in kmod_c.lower(),
        "no_raw_ec_ports_62_66_in_kmod": "outb(0x80" not in bus_h and "inb(0x66" not in bus_h,
        "hal_has_poll_timeout_and_eproto": "HWIO_DEFAULT_POLL_LIMIT" in hal_c
        and "return -ETIMEDOUT;" in hal_c
        and "return -EPROTO;" in hal_c,
        "hal_checks_lockdown": "hwio_is_locked_down" in hal_c,
    }
    return {
        "opcodes": {k: f"0x{v:02x}" for k, v in sorted(opcodes.items(), key=lambda kv: kv[1])},
        "opcode_count": len(opcodes),
        "hardening_checks": checks,
        "all_hardening_passed": all(checks.values()),
    }


# ---------------------------------------------------------------------------
# 3-Module Cross-Matrix Builder
# ---------------------------------------------------------------------------
def build_3module_cross_matrix(modules_static: list, modules_emu: list, port_info: dict) -> dict:
    """Build unified comparison matrix across sorted [0], [1], [2] and hardened port."""
    names = [m["filename"] for m in modules_static]
    # Per-function SHA-256 comparison across [0], [1], [2]
    all_fn_names = sorted(set().union(*(m["functions"].keys() for m in modules_static)))
    fn_matrix = []
    semantically_changed_62_vs_68 = []
    for fn in all_fn_names:
        row = {"function": fn}
        shas = []
        for idx, m in enumerate(modules_static):
            f = m["functions"].get(fn)
            if f:
                row[f"m{idx}"] = {
                    "section": f["section"],
                    "offset": f"0x{f['offset']:x}",
                    "size": f["size"],
                    "dwarf_line": f["dwarf_line"],
                    "sha256_12": f["code_sha256"][:12],
                    "hw_ops": f["hw_ops"],
                }
                shas.append(f["code_sha256"])
            else:
                row[f"m{idx}"] = None
                shas.append(None)
        row["identical_all_3"] = len(set(shas)) == 1 and shas[0] is not None
        row["identical_0_2"] = (len(shas) >= 3 and shas[0] == shas[2] and shas[0] is not None)
        row["identical_0_1"] = (len(shas) >= 2 and shas[0] == shas[1] and shas[0] is not None)
        if not row["identical_0_2"] and fn in (
            "mem_read8",
            "mem_read16",
            "mem_read32",
            "mem_read64",
            "mem_write8",
            "mem_write16",
            "mem_write32",
            "mem_write64",
            "myinit",
        ):
            semantically_changed_62_vs_68.append(fn)
        fn_matrix.append(row)

    # Classification buckets for delta audit
    deltas = [
        {
            "area": "ioctl_surface",
            "legacy_3mods": "unlocked_ioctl=NULL, compat_ioctl=NULL in all 3 .ko builds",
            "hardened_port": "Read-only OCTOOL_HWIO_GET_CAPS_V1 (_IOR('O', 0x80, 32B)); others -ENOTTY",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "privilege_gating",
            "legacy_3mods": "ZERO capability checks in open()/read()/write()/mmap()",
            "hardened_port": "CAP_SYS_RAWIO + CAP_SYS_ADMIN (allow_unpriv=0 default) in hwio_open(); -EPERM",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "opcode_0x19_amd_special",
            "legacy_3mods": "Raw rdmsr(RCX=0xC0011012, RBX=data0, RSI=0) without _ASM_EXTABLE (#GP oops hazard)",
            "hardened_port": "Explicitly refused with -EOPNOTSUPP (3.A invariant; unused by shipped GUI)",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "ec_access_and_polling",
            "legacy_3mods": "Raw unlocked ports 0x62/0x66; wait_ec_free/wait_obf clobber EAX -> infinite hang; 0xFF fake data",
            "hardened_port": "ACPI ec_read/ec_write + octool_ec_lock mutex + atomic 0x52/0x53 banked EC + bounded helpers",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "mmio_0x0a_to_0x11_success",
            "legacy_3mods": "6.2: ioremap(phys,w)+readq+2xprintk; 6.8/6.17: 1-page ioremap OOB + split 2xreadl + mem_read32 race",
            "hardened_port": "Exact 0x0a..0x11 wire parity on success + mmio_map_bounds 2-page guard + atomic readq + smp_wmb()",
            "classification": "Exact Parity",
        },
        {
            "area": "mmio_error_completion_word",
            "legacy_3mods": "Never checks ioremap NULL; never encodes error in pt[0] (always 1ULL or kernel oops)",
            "hardened_port": "((u64)(u32)rc << 32) | 1; HAL decodes errno/-EPROTO; legacy GUI spins on != 1 (keep isolated)",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "pci_extended_config",
            "legacy_3mods": "Unlocked CF8/CFC; rdpci misses in CFC & uses 0xDFFFFFFF; wrpci uses decimal 1e6/32k/4k",
            "hardened_port": "PCI core pci_get_domain_bus_and_slot + pdev->cfg_size (up to 4096 B) + pci_cfg_access_trylock",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "msr_cpuid_rdtsc_execution",
            "legacy_3mods": "kthread_create_on_cpu (breaks <5.17, unchecked ERR_PTR oops), raw rdmsr/wrmsr, uninit CPUID ECX",
            "hardened_port": "rdmsr_safe_on_cpu/wrmsr_safe_on_cpu + smp_call_function_single + cpuid_count(leaf,sub) + cpu_online",
            "classification": "Intentional Security Hardening",
        },
        {
            "area": "cpu_topology_core_id_array",
            "legacy_3mods": "0x18 my_processor_cores writes count + per-CPU core_id array to pt[2..]",
            "hardened_port": "0x60 OCTOOL_OP_CPU_CORES returns num_online_cpus() only; userspace reads sysfs topology/core_id",
            "classification": "Benign Hardware Compatibility Gap for Wave 2",
        },
        {
            "area": "legacy_init_open_mmio_probes",
            "legacy_3mods": "Unconditional ioremap(0xfed80000) in myinit & ioremap(0xfedc0020) in open with NULL deref & leak",
            "hardened_port": "Zero hardware probes on insmod/open; clean cdev/class lifecycle with IS_ERR checks",
            "classification": "Intentional Security Hardening",
        },
    ]

    return {
        "module_names_sorted": names,
        "function_count_per_module": [m["unique_function_count"] for m in modules_static],
        "semantically_changed_62_vs_68": semantically_changed_62_vs_68,
        "identical_raw_bytes_all_3": [r["function"] for r in fn_matrix if r["identical_all_3"]],
        "function_matrix": fn_matrix,
        "emulation_summary": [
            {
                "filename": m["filename"],
                "dispatched_opcodes": sum(1 for v in e.get("dispatch_table", {}).values() if v is not None),
                "mem_read32_done_before_result": e.get("mmio", {}).get("mem_read32", {}).get("done_before_result_race"),
                "mem_read64_split_32bit": e.get("mmio", {}).get("mem_read64", {}).get("split_32bit_reads"),
                "mem_read32_page_cross_fault": e.get("mmio", {}).get("mem_read32_page_cross", {}).get("unmapped_oob_fault"),
                "wait_ec_free_infinite_hang": e.get("ec", {}).get("wait_ec_free_ibf_stuck", {}).get("infinite_hang"),
                "wait_obf_infinite_hang": e.get("ec", {}).get("wait_obf_zero_stuck", {}).get("infinite_hang"),
                "rdpci_ext_phys": e.get("pci", {}).get("rdpci_ext_intel_1_2_3_0x100", {}).get("ioremap_phys"),
                "wrpci_ext_intel_phys": e.get("pci", {}).get("wrpci_ext_intel_1_2_3_0x100", {}).get("ioremap_phys"),
                "cpuid_stale_ecx_leaked": e.get("cpu", {}).get("cpuid_uninit_ecx", {}).get("stale_ecx_leaked"),
                "read_scaled_8x_bug": e.get("fops_runtime", {}).get("read_scaled_offset_oob", {}).get("scaled_by_8_bug"),
            }
            for m, e in zip(modules_static, modules_emu)
        ],
        "port_hardening": port_info,
        "delta_classifications": deltas,
    }


# ---------------------------------------------------------------------------
# Clean-Room Synthetic ET_REL ELF64 Builder for CI-Safe --selftest
# (ZERO raw bytes from vendor .ko modules; 100% hand-authored test opcodes)
# ---------------------------------------------------------------------------
def build_synthetic_et_rel(
    *,
    vermagic: str,
    srcversion: str,
    varlen_modversions: bool,
    mem_read32_done_first: bool,
    mem_read64_split_32: bool,
    ec_clobber_hang: bool,
) -> bytes:
    """Construct a minimal, clean-room x86-64 ET_REL ELF64 object for --selftest."""
    shstr_chunks = [b"\x00"]
    str_chunks = [b"\x00"]

    def add_shstr(name: str) -> int:
        off = sum(len(c) for c in shstr_chunks)
        shstr_chunks.append(name.encode("ascii") + b"\x00")
        return off

    def add_str(name: str) -> int:
        off = sum(len(c) for c in str_chunks)
        str_chunks.append(name.encode("ascii") + b"\x00")
        return off

    # Synthesize clean-room x86-64 .text routines:
    # 1) parse_user_request(uint32_t uid):
    #    Reads cmd = user_request[0]->cmd; if cmd == 0x0c calls kthread_create_on_node(mem_read32, req, -1, "t")
    #    and wakes if <= -0x1000; if cmd == 0x02 calls kthread_create_on_cpu(read_msr, req, data1, "t")
    #    and ALWAYS wakes (testing unchecked ERR_PTR detection).
    text = bytearray()
    rela_text = []  # list of (offset, sym_name, rtype, addend)

    def align16(buf: bytearray):
        while len(buf) % 16:
            buf.append(0x90)

    fn_spans = {}

    # --- mem_read32(void *req) ---
    align16(text)
    off_mr32 = len(text)
    # push rbx; push r12; mov r12, rdi; mov rdi, [rdi+0x10]; mov esi, 4 (or 0x1000); call ioremap
    text += b"\x53\x41\x54\x49\x89\xfc\x48\x8b\x7f\x10"
    if mem_read32_done_first:
        # Page-align rdi &= ~0xfff, save offset in rbx, esi = 0x1000
        # mov rbx, rdi; and ebx, 0xfff; and rdi, -0x1000; mov esi, 0x1000
        text += b"\x48\x89\xfb\x81\xe3\xff\x0f\x00\x00\x48\x81\xe7\x00\xf0\xff\xff\xbe\x00\x10\x00\x00"
    else:
        # xor ebx, ebx; mov esi, 4
        text += b"\x31\xdb\xbe\x04\x00\x00\x00"
    text += b"\xe8\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "ioremap", R_X86_64_PLT32, -4))
    # mov ecx, [rax + rbx] ; mov rdx, [rip + p_data_addr]
    text += b"\x8b\x0c\x18\x48\x8b\x15\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "p_data_addr", R_X86_64_PC32, -4))
    if mem_read32_done_first:
        # Buggy order: pt[0] = 1 BEFORE pt[1] = ecx
        text += b"\x48\xc7\x02\x01\x00\x00\x00\x48\x89\x4a\x08"
    else:
        # Safe order: pt[1] = ecx BEFORE pt[0] = 1
        text += b"\x48\x89\x4a\x08\x48\xc7\x02\x01\x00\x00\x00"
    # mov rdi, rax; call iounmap; mov eax, 0x4d; pop r12; pop rbx; ret
    text += b"\x48\x89\xc7\xe8\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "iounmap", R_X86_64_PLT32, -4))
    text += b"\xb8\x4d\x00\x00\x00\x41\x5c\x5b\xc3"
    fn_spans["mem_read32"] = (off_mr32, len(text) - off_mr32)

    # --- mem_read64(void *req) ---
    align16(text)
    off_mr64 = len(text)
    text += b"\x53\x48\x8b\x7f\x10"
    if mem_read64_split_32:
        text += b"\x48\x89\xfb\x81\xe3\xff\x0f\x00\x00\x48\x81\xe7\x00\xf0\xff\xff\xbe\x00\x10\x00\x00"
    else:
        text += b"\x31\xdb\xbe\x08\x00\x00\x00"
    text += b"\xe8\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "ioremap", R_X86_64_PLT32, -4))
    if mem_read64_split_32:
        # Split 2x32-bit reads: mov ecx, [rax+rbx]; mov edx, [rax+rbx+4]; shl rdx,32; or rcx,rdx
        text += b"\x8b\x0c\x18\x8b\x54\x18\x04\x48\xc1\xe2\x20\x48\x09\xd1"
    else:
        # Single 64-bit load: mov rcx, [rax+rbx]
        text += b"\x48\x8b\x0c\x18"
    # mov rdx, [rip + p_data_addr]; mov [rdx+8], rcx; mov qword [rdx], 1; mov rdi, rax; call iounmap; mov eax, 0x4d; pop rbx; ret
    text += b"\x48\x8b\x15\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "p_data_addr", R_X86_64_PC32, -4))
    text += b"\x48\x89\x4a\x08\x48\xc7\x02\x01\x00\x00\x00\x48\x89\xc7\xe8\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "iounmap", R_X86_64_PLT32, -4))
    text += b"\xb8\x4d\x00\x00\x00\x5b\xc3"
    fn_spans["mem_read64"] = (off_mr64, len(text) - off_mr64)

    # --- wait_ec_free(void) ---
    align16(text)
    off_wec = len(text)
    if ec_clobber_hang:
        # Clean-room demonstration of EAX counter clobber bug:
        # mov eax, 0x3e8
        # L: mov edx, 0x66; xor eax, eax; in al, dx; mov ecx, eax; sub eax, 1; test cl, 2; jne L; ret
        text += b"\xb8\xe8\x03\x00\x00"
        loop_start = len(text)
        text += b"\xba\x66\x00\x00\x00\x31\xc0\xec\x89\xc1\x83\xe8\x01\xf6\xc1\x02"
        rel = loop_start - (len(text) + 2)
        text += struct.pack("<Bb", 0x75, rel)
        text += b"\xc3"
    else:
        # Bounded clean-room poll: mov ecx, 8; L: mov edx, 0x66; in al, dx; test al, 2; je done; dec ecx; jne L; done: ret
        text += b"\xb9\x08\x00\x00\x00"
        loop_start = len(text)
        text += b"\xba\x66\x00\x00\x00\xec\xa8\x02\x74\x04\xff\xc9"
        rel = loop_start - (len(text) + 2)
        text += struct.pack("<Bb", 0x75, rel)
        text += b"\xc3"
    fn_spans["wait_ec_free"] = (off_wec, len(text) - off_wec)

    # --- amd_read_special_address32(void *req) ---
    align16(text)
    off_amd = len(text)
    # mov rbx, [rdi+0x10]; xor esi, esi; mov ecx, 0xc0011012; rdmsr; mov eax, 0x4d; ret
    text += b"\x53\x48\x8b\x5f\x10\x31\xf6\xb9\x12\x10\x01\xc0\x0f\x32\xb8\x4d\x00\x00\x00\x5b\xc3"
    fn_spans["amd_read_special_address32"] = (off_amd, len(text) - off_amd)

    # --- RdCpuid_kernel(void *req) ---
    align16(text)
    off_cpuid = len(text)
    # Intentionally does NOT initialize ECX before cpuid!
    # push rbx; mov eax, [rdi+0x10]; cpuid; mov eax, 0x4d; pop rbx; ret
    text += b"\x53\x8b\x47\x10\x0f\xa2\xb8\x4d\x00\x00\x00\x5b\xc3"
    fn_spans["RdCpuid_kernel"] = (off_cpuid, len(text) - off_cpuid)

    # --- parse_user_request(uint32_t uid) ---
    align16(text)
    off_pur = len(text)
    # mov rsi, [rip + user_request]; mov rax, [rsi]
    text += b"\x48\x8b\x35\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "user_request", R_X86_64_PC32, -4))
    text += b"\x48\x8b\x06"
    # cmp rax, 0x0c; jne check_02 (patched dynamically below)
    text += b"\x48\x83\xf8\x0c\x75\x00"
    jcc_0c_patch = len(text) - 1
    # Case 0x0c: mov edi, mem_read32; mov edx, -1; mov ecx, .rodata.str1.1; call kthread_create_on_node
    text += b"\xbf\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "mem_read32", R_X86_64_32, 0))
    text += b"\xba\xff\xff\xff\xff\xb9\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, ".rodata.str1.1", R_X86_64_32, 0))
    text += b"\xe8\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "kthread_create_on_node", R_X86_64_PLT32, -4))
    # cmp rax, -0x1000; ja done_0c; mov rdi, rax; call wake_up_process; done_0c: ret
    text += b"\x48\x3d\x00\xf0\xff\xff\x77\x08\x48\x89\xc7\xe8\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "wake_up_process", R_X86_64_PLT32, -4))
    text += b"\xc3"
    # Patch jne check_02 displacement
    text[jcc_0c_patch] = len(text) - (jcc_0c_patch + 1)
    # check_02: cmp rax, 0x02; jne ret_none (patched dynamically below)
    text += b"\x48\x83\xf8\x02\x75\x00"
    jcc_02_patch = len(text) - 1
    # Case 0x02: mov edi, amd_read_special_address32; mov rdx, [rsi+0x18]; mov ecx, .rodata.str1.1;
    # call kthread_create_on_cpu; mov rdi, rax; call wake_up_process (UNCHECKED ERR_PTR!); ret
    text += b"\xbf\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "amd_read_special_address32", R_X86_64_32, 0))
    text += b"\x48\x8b\x56\x18\xb9\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, ".rodata.str1.1", R_X86_64_32, 0))
    text += b"\xe8\x00\x00\x00\x00"
    rela_text.append((len(text) - 4, "kthread_create_on_cpu", R_X86_64_PLT32, -4))
    text += b"\x48\x89\xc7\xe8\x00\x00\x00\x00\xc3"
    rela_text.append((len(text) - 5, "wake_up_process", R_X86_64_PLT32, -4))
    # Patch jne ret_none displacement
    text[jcc_02_patch] = len(text) - (jcc_02_patch + 1)
    # ret_none: ret
    text += b"\xc3"
    fn_spans["parse_user_request"] = (off_pur, len(text) - off_pur)

    # Synthetic .rodata.str1.1, .rodata (fops with all zeros => NULL unlocked_ioctl/compat_ioctl),
    # .modinfo, __versions, .bss (user_request[1], p_data_addr[1])
    rodata_str = b"synth.kthread\x00"
    rodata = b"\x00" * 160  # fops object (0 relocs => NULL ioctl slots)
    modinfo = (
        f"name=synth_kmod\x00version=1.0.0\x00license=GPL\x00"
        f"srcversion={srcversion}\x00vermagic={vermagic}\x00"
    ).encode("ascii")
    if varlen_modversions:
        # Variable-length u32 len + u32 crc + nul-padded name (16 B entry)
        modvers = struct.pack("<II", 16, 0x12345678) + b"ioremap\x00"
    else:
        modvers = struct.pack("<Q", 0x12345678) + b"ioremap" + b"\x00" * (56 - 7)

    # Sections table:
    # 0: NULL
    # 1: .text (PROGBITS, AX)
    # 2: .rodata.str1.1 (PROGBITS, A)
    # 3: .rodata (PROGBITS, A)
    # 4: .modinfo (PROGBITS, A)
    # 5: __versions (PROGBITS, A)
    # 6: .bss (NOBITS, WA, size=32)
    # 7: .symtab (SYMTAB)
    # 8: .strtab (STRTAB)
    # 9: .rela.text (RELA, link=7, info=1)
    # 10: .shstrtab (STRTAB)
    shnames = [
        0,
        add_shstr(".text"),
        add_shstr(".rodata.str1.1"),
        add_shstr(".rodata"),
        add_shstr(".modinfo"),
        add_shstr("__versions"),
        add_shstr(".bss"),
        add_shstr(".symtab"),
        add_shstr(".strtab"),
        add_shstr(".rela.text"),
        add_shstr(".shstrtab"),
    ]

    # Build .symtab: local symbols first, then global symbols
    # Index 0: STN_UNDEF
    syms = [(0, 0, 0, 0, 0, 0)]
    sym_idx = {}

    # Local section symbol for .rodata.str1.1 (STT_SECTION = 3, STB_LOCAL = 0)
    sym_idx[".rodata.str1.1"] = len(syms)
    syms.append((0, 0x03, 0, 2, 0, 0))
    # Local fops object in .rodata (STT_OBJECT = 1, STB_LOCAL = 0)
    sym_idx["fops"] = len(syms)
    syms.append((add_str("fops"), 0x01, 0, 3, 0, len(rodata)))

    first_global = len(syms)
    # Global objects in .bss
    sym_idx["user_request"] = len(syms)
    syms.append((add_str("user_request"), (1 << 4) | 1, 0, 6, 0, 8))
    sym_idx["p_data_addr"] = len(syms)
    syms.append((add_str("p_data_addr"), (1 << 4) | 1, 0, 6, 8, 8))

    # Global functions in .text (STB_GLOBAL=1, STT_FUNC=2)
    for fname, (foff, fsz) in fn_spans.items():
        sym_idx[fname] = len(syms)
        syms.append((add_str(fname), (1 << 4) | 2, 0, 1, foff, fsz))

    # Undefined external symbols
    for ext in ("ioremap", "iounmap", "kthread_create_on_node", "kthread_create_on_cpu", "wake_up_process"):
        sym_idx[ext] = len(syms)
        syms.append((add_str(ext), (1 << 4) | 0, 0, 0, 0, 0))

    symtab_bytes = b"".join(struct.pack("<IBBHQQ", *s) for s in syms)
    strtab_bytes = b"".join(str_chunks)
    shstrtab_bytes = b"".join(shstr_chunks)
    rela_bytes = b"".join(
        struct.pack("<QQq", roff, (sym_idx[sname] << 32) | rtype, addend)
        for roff, sname, rtype, addend in rela_text
    )

    # Assemble ELF file layout
    out = bytearray(64)  # ELF64 header placeholder
    sec_payloads = [
        (1, 1, 6, bytes(text), 16, 0, 0, 0),           # .text
        (2, 1, 0x32, rodata_str, 1, 0, 0, 1),          # .rodata.str1.1
        (3, 1, 2, rodata, 8, 0, 0, 0),                 # .rodata
        (4, 1, 2, modinfo, 1, 0, 0, 0),                # .modinfo
        (5, 1, 2, modvers, 8, 0, 0, 0),                # __versions
        (6, 8, 3, b"", 8, 0, 0, 0),                    # .bss (SHT_NOBITS=8, size=32 below)
        (7, 2, 0, symtab_bytes, 8, 8, first_global, 24),  # .symtab
        (8, 3, 0, strtab_bytes, 1, 0, 0, 0),           # .strtab
        (9, 4, 0x40, rela_bytes, 8, 7, 1, 24),         # .rela.text
        (10, 3, 0, shstrtab_bytes, 1, 0, 0, 0),        # .shstrtab
    ]
    shdrs = [struct.pack("<IIQQQQIIQQ", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)]
    for idx, stype, sflags, payload, align, link, info, entsz in sec_payloads:
        while len(out) % max(align, 1):
            out.append(0)
        foff = len(out)
        if stype != 8:
            out += payload
            ssize = len(payload)
        else:
            ssize = 32
        shdrs.append(
            struct.pack(
                "<IIQQQQIIQQ",
                shnames[idx],
                stype,
                sflags,
                0,
                foff,
                ssize,
                link,
                info,
                align,
                entsz,
            )
        )
    while len(out) % 8:
        out.append(0)
    shoff = len(out)
    for sh in shdrs:
        out += sh

    # Fill ELF64 header
    ehdr = struct.pack(
        "<16sHHIQQQIHHHHHH",
        b"\x7fELF\x02\x01\x01" + b"\x00" * 9,
        1,       # ET_REL
        62,      # EM_X86_64
        1,       # EV_CURRENT
        0,       # e_entry
        0,       # e_phoff
        shoff,   # e_shoff
        0,       # e_flags
        64,      # e_ehsize
        0,       # e_phentsize
        0,       # e_phnum
        64,      # e_shentsize
        len(shdrs),
        10,      # e_shstrndx (.shstrtab)
    )
    out[:64] = ehdr
    return bytes(out)


def run_selftest(port_dir: Path, require_full: bool) -> int:
    if require_full and not (HAS_PYELFTOOLS and HAS_CAPSTONE and HAS_UNICORN):
        print("FAIL: --require-full set but pyelftools/capstone/unicorn missing", file=sys.stderr)
        return 2

    # Build 3 synthetic ET_REL modules representing 6.8, 6.17, and 6.2 profiles
    synth_blobs = [
        (
            "synth_0_68.ko",
            build_synthetic_et_rel(
                vermagic="6.8.0-synth SMP preempt mod_unload modversions",
                srcversion="SYNTH5981",
                varlen_modversions=False,
                mem_read32_done_first=True,
                mem_read64_split_32=True,
                ec_clobber_hang=True,
            ),
        ),
        (
            "synth_1_617.ko",
            build_synthetic_et_rel(
                vermagic="6.17.0-synth SMP preempt mod_unload modversions",
                srcversion="SYNTH5981",
                varlen_modversions=False,
                mem_read32_done_first=True,
                mem_read64_split_32=True,
                ec_clobber_hang=True,
            ),
        ),
        (
            "synth_2_62.ko",
            build_synthetic_et_rel(
                vermagic="6.2.0-synth SMP preempt mod_unload modversions",
                srcversion="SYNTH20CB",
                varlen_modversions=True,
                mem_read32_done_first=False,
                mem_read64_split_32=False,
                ec_clobber_hang=True,
            ),
        ),
    ]

    # Always verify stdlib ELF64 parser
    for name, blob in synth_blobs:
        hdr = parse_elf64_header_stdlib(blob)
        assert hdr["e_type"] == 1 and hdr["e_machine"] == 62, f"{name}: bad ELF64 header"
        sec_names = {s["name"] for s in hdr["sections"]}
        assert {".text", ".rodata", ".modinfo", "__versions", ".symtab"}.issubset(sec_names)

    port_info = None
    if port_dir and (port_dir / "kmod" / "octool_hwio.c").is_file():
        port_info = inspect_port_hardening(port_dir)
        assert port_info["all_hardening_passed"], f"port hardening failed: {port_info['hardening_checks']}"

    backends = ["stdlib-elf64"]
    if HAS_PYELFTOOLS and HAS_CAPSTONE:
        backends.append("pyelftools+capstone")
        statics = [inspect_ko_static(blob, name) for name, blob in synth_blobs]
        assert statics[0]["modversions"]["format"] == "fixed_64b"
        assert statics[2]["modversions"]["format"] == "varlen_packed_u32_len_crc"
        assert statics[2]["unique_function_count"] == 6
        assert statics[2]["fops"]["present"] and len(statics[2]["fops"]["relocations"]) == 0
        assert "rdmsr" in " ".join(statics[2]["functions"]["amd_read_special_address32"]["hw_ops"])

        emus = []
        if HAS_UNICORN:
            backends.append("unicorn")
            for st, (_, blob) in zip(statics, synth_blobs):
                emus.append(run_ko_emulation_suite(blob, st))
            # Verify 6.8/6.17 vs 6.2 synthetic semantic deltas
            assert emus[0]["mmio"]["mem_read32"]["done_before_result_race"] is True
            assert emus[2]["mmio"]["mem_read32"]["done_before_result_race"] is False
            assert emus[0]["mmio"]["mem_read64"]["split_32bit_reads"] is True
            assert emus[2]["mmio"]["mem_read64"]["atomic_64bit_read"] is True
            assert emus[0]["mmio"]["mem_read32_page_cross"]["unmapped_oob_fault"] is True
            assert emus[2]["mmio"]["mem_read32_page_cross"]["unmapped_oob_fault"] is False
            assert emus[2]["ec"]["wait_ec_free_ibf_stuck"]["infinite_hang"] is True
            assert emus[2]["cpu"]["amd_special_0x19"]["msr"] == "0xc0011012"
            assert emus[2]["cpu"]["cpuid_uninit_ecx"]["stale_ecx_leaked"] is True
            assert emus[2]["kthread_err_ptr_handling"]["0x02"]["wake_on_einval"] is True
            assert emus[2]["kthread_err_ptr_handling"]["0x0c"]["wake_on_einval"] is False

            # Also verify bounded clean-room EC loop terminates cleanly
            bounded_blob = build_synthetic_et_rel(
                vermagic="6.2.0-bounded",
                srcversion="SYNTHBND",
                varlen_modversions=True,
                mem_read32_done_first=False,
                mem_read64_split_32=False,
                ec_clobber_hang=False,
            )
            bounded_emu = run_ko_emulation_suite(bounded_blob, inspect_ko_static(bounded_blob, "bounded.ko"))
            assert bounded_emu["ec"]["wait_ec_free_ibf_stuck"]["infinite_hang"] is False
            assert bounded_emu["ec"]["wait_ec_free_ibf_stuck"]["port66_reads"] == 8

            matrix = build_3module_cross_matrix(statics, emus, port_info or {})
            assert len(matrix["module_names_sorted"]) == 3
            assert any(
                d["area"] == "opcode_0x19_amd_special" and d["classification"] == "Intentional Security Hardening"
                for d in matrix["delta_classifications"]
            )

    print(
        f"SELFTEST PASS: backends={','.join(backends)}; "
        f"synth_modules=3; port_hardening={'PASS' if port_info and port_info['all_hardening_passed'] else 'SKIPPED'}"
    )
    return 0


def run_kmod_dir(kmod_dir: Path, port_dir: Path, target_index: int, output_json: Path) -> int:
    if not (HAS_PYELFTOOLS and HAS_CAPSTONE and HAS_UNICORN):
        print("FAIL: --kmod-dir requires pyelftools, capstone, and unicorn", file=sys.stderr)
        return 2
    ko_files = sorted(kmod_dir.glob("*.ko"), key=lambda p: p.name)
    if len(ko_files) <= target_index:
        print(f"FAIL: expected at least {target_index + 1} *.ko files in {kmod_dir}, found {len(ko_files)}", file=sys.stderr)
        return 1

    statics = []
    emus = []
    for p in ko_files:
        blob = p.read_bytes()
        st = inspect_ko_static(blob, p.name)
        em = run_ko_emulation_suite(blob, st)
        statics.append(st)
        emus.append(em)

    port_info = inspect_port_hardening(port_dir) if port_dir and (port_dir / "kmod" / "octool_hwio.c").is_file() else {}
    matrix = build_3module_cross_matrix(statics, emus, port_info)
    target_static = statics[target_index]
    target_emu = emus[target_index]

    # Strip full per-instruction arrays from default stdout summary; keep rich metadata in JSON
    report = {
        "schema": "r10-kmod-2-rea-v1",
        "target_index": target_index,
        "target_module": target_static["filename"],
        "sorted_modules": [p.name for p in ko_files],
        "target_static": {
            k: v
            for k, v in target_static.items()
            if k != "functions"
        },
        "target_functions": {
            name: {k: v for k, v in fn.items() if k != "insns"}
            for name, fn in sorted(target_static["functions"].items(), key=lambda kv: (kv[1]["section"], kv[1]["offset"]))
        },
        "target_emulation": target_emu,
        "cross_matrix_3mod": matrix,
    }

    if output_json is not None:
        output_json.parent.mkdir(parents=True, exist_ok=True)
        output_json.write_bytes((json.dumps(report, indent=2) + "\n").encode("utf-8"))

    # Concise human-readable summary
    print(f"Sorted *.ko ({len(ko_files)}): {[p.name for p in ko_files]}")
    print(
        f"Target [{target_index}] {target_static['filename']}: "
        f"{target_static['bytes']} B, sha256={target_static['sha256'][:16]}..., "
        f"vermagic={target_static['modinfo'].get('vermagic')}, "
        f"srcversion={target_static['modinfo'].get('srcversion')}, "
        f"STT_FUNC={target_static['stt_func_total']} ({target_static['unique_function_count']} unique + "
        f"{target_static['prefix_symbol_count']} __pfx_), "
        f"modversions={target_static['modversions']['format']}({target_static['modversions']['count']})"
    )
    print(
        f"  fops ioctl slots: {target_static['fops'].get('ioctl_slots')} | "
        f"ksymtabs={len(target_static['ksymtab_sections'])} | "
        f"extables={len(target_static['extable_sections'])} | "
        f"security/bus imports={len(target_static['security_or_bus_kernel_imports'])}"
    )
    print("3-Module Unicorn Cross-Matrix Summary:")
    for row in matrix["emulation_summary"]:
        print(
            f"  {row['filename']:20s} opcodes={row['dispatched_opcodes']} "
            f"r32_race={row['mem_read32_done_before_result']} "
            f"r64_split={row['mem_read64_split_32bit']} "
            f"page_cross_oob={row['mem_read32_page_cross_fault']} "
            f"ec_hang={row['wait_ec_free_infinite_hang']}/{row['wait_obf_infinite_hang']} "
            f"rdpci_ext={row['rdpci_ext_phys']} wrpci_ext_intel={row['wrpci_ext_intel_phys']} "
            f"cpuid_ecx_leak={row['cpuid_stale_ecx_leaked']} read_8x_oob={row['read_scaled_8x_bug']}"
        )
    if port_info:
        print(
            f"Hardened port/kmod + port/hal: opcodes={port_info['opcode_count']} "
            f"hardening_checks={sum(port_info['hardening_checks'].values())}/{len(port_info['hardening_checks'])} "
            f"all_passed={port_info['all_hardening_passed']}"
        )
        assert port_info["all_hardening_passed"], "Hardened port/kmod invariant check failed!"
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kmod-dir", type=Path, help="Directory containing legacy *.ko modules (e.g. octool-linux)")
    parser.add_argument(
        "--port-dir",
        type=Path,
        default=Path(__file__).resolve().parents[2] / "port",
        help="Path to clean-room port/ directory (read-only)",
    )
    parser.add_argument("--target-index", type=int, default=2, help="Alphabetical index into sorted *.ko (default: 2)")
    parser.add_argument("--output-json", type=Path, help="Optional JSON report output path")
    parser.add_argument("--selftest", action="store_true", help="Run CI-safe synthetic self-test")
    parser.add_argument("--require-full", action="store_true", help="Require pyelftools+capstone+unicorn in --selftest")
    args = parser.parse_args()

    if args.selftest:
        return run_selftest(args.port_dir, args.require_full)
    if args.kmod_dir:
        return run_kmod_dir(args.kmod_dir, args.port_dir, args.target_index, args.output_json)
    parser.error("specify either --selftest or --kmod-dir <path>")
    return 2


if __name__ == "__main__":
    raise SystemExit(main())

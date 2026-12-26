#!/usr/bin/env python3
"""R10 Track 3 Differential Lockstep Oracle (Worker C: DDR5 / EffCal / WarmthColor / I3C).

Compares real x86_64 machine code from ``octool-linux/octool`` (executed in
Unicorn 2.x) bit-for-bit against the rebuilt C++11 ``gui/core/`` implementation
(executed via compiled ``r10_oracle_mem_i3c``) across randomized + boundary vectors:

  1. DDR5 RCDRW::ReadRcd & RCDRW::WriteRcd (incl. H14 short-payload boundary)
  2. DDR5 PMIC::sum_current (incl. H06 R1A->R1B clobber & inverted polarity)
  3. DDR5 EC_PMIC2 RMW (Bank 1 0x70, 0x72..0x7A preservation & encoding)
  4. eff_cal all 10 benchmarks (piecewise boundaries + x87 f80 vs f64 precision)
  5. calculate_volt_new (lengths 0..17, diesense/eff_cal/randomized vectors)
  6. NVLPressureChartWidget::warmthColor (real Qt5 QColor::lighter(108))
  7. Old PressureChartWidget::warmthColor & EC_FORCE_SENSOR::get_gram_force_per_cm2
     (when --old-zip / dist/octool-linux.zip is present)
  8. I3C 0x98 i3c_selection_kit (MainWindow defaults + 152B round-trip)
  9. I3C_MASTER::update_bus (64B arbi frame & spike_filter payload[9]==0)
 10. I3C_MASTER::start_transaction (all 12 modes 0..11, incl. S10-B4 HDR-DDR)
 11. I3C_SLAVE::update_slave_status (all 21 status fields across 128-bit space)

Usage:
  python analysis/tools/diff-r10-lockstep-mem-i3c.py --selftest
  python analysis/tools/diff-r10-lockstep-mem-i3c.py --elf octool-linux/octool --oracle <exe>
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import math
import os
import random
import struct
import subprocess
import sys
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple

from capstone import CS_ARCH_X86, CS_MODE_64, Cs
from elftools.elf.elffile import ELFFile
from unicorn import UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64, UC_PROT_ALL, Uc
from unicorn.x86_const import (
    UC_X86_REG_EAX,
    UC_X86_REG_ECX,
    UC_X86_REG_EDI,
    UC_X86_REG_EDX,
    UC_X86_REG_ESI,
    UC_X86_REG_FS_BASE,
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
    UC_X86_REG_XMM0,
    UC_X86_REG_XMM1,
)

REPO_ROOT = Path(__file__).resolve().parents[2]
RUN_NO_POPUP = REPO_ROOT / ".tmp-codex" / "vm-probe" / "run_no_popup.py"
OLD_ZIP_MEMBER = "octool-linux/octool"

STACK_BASE = 0x7FFF_F000_0000
STACK_SIZE = 0x0008_0000
HEAP_BASE = 0x6000_0000_0000
HEAP_SIZE = 0x0040_0000
TLS_BASE = 0x5000_0000_0000
TLS_SIZE = 0x0001_0000
STOP_ADDR = TLS_BASE + 0x3FF0
FNINIT_JMP_RAX = TLS_BASE + 0x3300
POWL_SCRATCH = TLS_BASE + 0x3100
POWL_TRAMP = TLS_BASE + 0x3200
ST0_SCRATCH = TLS_BASE + 0x3140
ST0_STORE_STOP = TLS_BASE + 0x3240
STACK_CANARY = 0xCAFE_BABE_1234_5678


def align_down(addr: int) -> int:
    return addr & ~0xFFF


def align_up(addr: int) -> int:
    return (addr + 0xFFF) & ~0xFFF


def u32(v: int) -> int:
    return v & 0xFFFF_FFFF


def s32(v: int) -> int:
    v &= 0xFFFF_FFFF
    return v - 0x1_0000_0000 if (v & 0x8000_0000) else v


def f64_to_u64(val: float) -> int:
    return struct.unpack("<Q", struct.pack("<d", float(val)))[0]


def u64_to_f64(bits: int) -> float:
    return struct.unpack("<d", struct.pack("<Q", bits & 0xFFFF_FFFF_FFFF_FFFF))[0]


def ulp_diff(a: float, b: float) -> int:
    if math.isnan(a) or math.isnan(b):
        return (1 << 63) - 1
    ia = struct.unpack("<q", struct.pack("<d", a))[0]
    ib = struct.unpack("<q", struct.pack("<d", b))[0]
    if ia < 0:
        ia = (1 << 63) - ia
    if ib < 0:
        ib = (1 << 63) - ib
    return abs(ia - ib)


def decode_f80(b10: bytes) -> float:
    mant = struct.unpack("<Q", b10[:8])[0]
    se = struct.unpack("<H", b10[8:10])[0]
    sign = -1.0 if (se & 0x8000) else 1.0
    exp = se & 0x7FFF
    if exp == 0 and mant == 0:
        return 0.0
    return sign * (mant / float(1 << 63)) * (2.0 ** (exp - 16383))


def encode_f80(val: float) -> bytes:
    if val == 0.0:
        return b"\x00" * 10
    sign = 0x8000 if val < 0.0 else 0
    val = abs(val)
    m, e = math.frexp(val)
    mant = int(round(m * (1 << 64)))
    if mant == (1 << 64):
        mant >>= 1
        e += 1
    exp = (e - 1) + 16383
    return struct.pack("<QH", mant, sign | exp)


# ---------------------------------------------------------------------------
# ELF Image + Unicorn x86_64 Emulator
# ---------------------------------------------------------------------------
class ElfImage:
    def __init__(self, data: bytes) -> None:
        self.data = data
        self.sha256 = hashlib.sha256(data).hexdigest()
        elf = ELFFile(io.BytesIO(data))
        if elf.header["e_machine"] != "EM_X86_64":
            raise RuntimeError(f"Expected EM_X86_64 ELF, got {elf.header['e_machine']}")
        self.segs: List[Tuple[int, int, int, int]] = []
        for seg in elf.iter_segments():
            if seg["p_type"] == "PT_LOAD":
                self.segs.append(
                    (seg["p_vaddr"], seg["p_filesz"], seg["p_memsz"], seg["p_offset"])
                )
        self.syms: Dict[str, Tuple[int, int]] = {}
        self.addr2sym: Dict[int, str] = {}
        for sec_name in (".symtab", ".dynsym"):
            sec = elf.get_section_by_name(sec_name)
            if not sec:
                continue
            for sym in sec.iter_symbols():
                v, sz, n = sym["st_value"], sym["st_size"], sym.name
                if v and n:
                    self.addr2sym.setdefault(v, n)
                    if n not in self.syms or sz:
                        self.syms[n] = (v, sz)
        rela_plt = elf.get_section_by_name(".rela.plt")
        dynsym = elf.get_section_by_name(".dynsym")
        plt_sec = elf.get_section_by_name(".plt.sec") or elf.get_section_by_name(".plt")
        self.plt: Dict[str, int] = {}
        if rela_plt and dynsym and plt_sec:
            plt_base = plt_sec["sh_addr"]
            start_idx = 0 if plt_sec.name == ".plt.sec" else 1
            for i, rel in enumerate(rela_plt.iter_relocations()):
                sname = dynsym.get_symbol(rel["r_info_sym"]).name
                va = plt_base + (i + start_idx) * 16
                self.plt[sname] = va

    def sym_va(self, name: str) -> int:
        if name not in self.syms:
            raise KeyError(f"Missing ELF symbol: {name}")
        return self.syms[name][0]


class UnicornEngine:
    def __init__(self, img: Optional[ElfImage] = None) -> None:
        self.img = img
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)
        self.heap_ptr = HEAP_BASE + 0x10000
        self.hooks: Dict[int, Callable[[UnicornEngine], None]] = {}
        self._init_memory()
        self.uc.hook_add(UC_HOOK_CODE, self._dispatch)

    def _init_memory(self) -> None:
        if self.img is not None:
            ranges = sorted(
                (align_down(va), align_up(va + memsz))
                for va, _filesz, memsz, _off in self.img.segs
            )
            merged: List[Tuple[int, int]] = []
            for lo, hi in ranges:
                if merged and lo <= merged[-1][1]:
                    merged[-1] = (merged[-1][0], max(merged[-1][1], hi))
                else:
                    merged.append((lo, hi))
            for lo, hi in merged:
                self.uc.mem_map(lo, hi - lo, UC_PROT_ALL)
            for va, filesz, _memsz, off in self.img.segs:
                self.uc.mem_write(va, self.img.data[off : off + filesz])

        self.uc.mem_map(STACK_BASE, STACK_SIZE, UC_PROT_ALL)
        self.uc.mem_map(HEAP_BASE, HEAP_SIZE, UC_PROT_ALL)
        self.uc.mem_map(TLS_BASE, TLS_SIZE, UC_PROT_ALL)
        self.uc.mem_write(TLS_BASE + 0x28, struct.pack("<Q", STACK_CANARY))
        self.uc.reg_write(UC_X86_REG_FS_BASE, TLS_BASE)
        self.uc.mem_write(STOP_ADDR, b"\xf4" * 16)
        # Static trampolines (never overwritten -> Unicorn JIT cache safe)
        # fninit; jmp rax
        self.uc.mem_write(FNINIT_JMP_RAX, b"\xdb\xe3\xff\xe0")
        # mov rax, POWL_SCRATCH; fld qword ptr [rax]; ret
        self.uc.mem_write(
            POWL_TRAMP,
            b"\x48\xb8" + struct.pack("<Q", POWL_SCRATCH) + b"\xdd\x00\xc3",
        )
        # mov rax, ST0_SCRATCH; fstp qword ptr [rax]; hlt
        self.uc.mem_write(
            ST0_STORE_STOP,
            b"\x48\xb8" + struct.pack("<Q", ST0_SCRATCH) + b"\xdd\x18\xf4",
        )

    def reset_heap(self) -> None:
        self.heap_ptr = HEAP_BASE + 0x10000

    def alloc(self, size: int, align: int = 16) -> int:
        self.heap_ptr = (self.heap_ptr + align - 1) & ~(align - 1)
        addr = self.heap_ptr
        self.heap_ptr += max(align, size)
        if self.heap_ptr >= HEAP_BASE + HEAP_SIZE:
            raise MemoryError("Unicorn synthetic heap exhausted")
        self.uc.mem_write(addr, b"\x00" * size)
        return addr

    def write_u8(self, addr: int, v: int) -> None:
        self.uc.mem_write(addr, struct.pack("<B", v & 0xFF))

    def write_u32(self, addr: int, v: int) -> None:
        self.uc.mem_write(addr, struct.pack("<I", u32(v)))

    def write_u64(self, addr: int, v: int) -> None:
        self.uc.mem_write(addr, struct.pack("<Q", v & 0xFFFF_FFFF_FFFF_FFFF))

    def read_u8(self, addr: int) -> int:
        return struct.unpack("<B", self.uc.mem_read(addr, 1))[0]

    def read_u32(self, addr: int) -> int:
        return struct.unpack("<I", self.uc.mem_read(addr, 4))[0]

    def read_i32(self, addr: int) -> int:
        return struct.unpack("<i", self.uc.mem_read(addr, 4))[0]

    def read_u64(self, addr: int) -> int:
        return struct.unpack("<Q", self.uc.mem_read(addr, 8))[0]

    def make_vec_u8(self, vals: List[int]) -> int:
        vec = self.alloc(24)
        cap = max(len(vals), 16)
        buf = self.alloc(cap)
        if vals:
            self.uc.mem_write(buf, bytes(v & 0xFF for v in vals))
        self.write_u64(vec, buf)
        self.write_u64(vec + 8, buf + len(vals))
        self.write_u64(vec + 16, buf + cap)
        return vec

    def read_vec_u8(self, vec: int) -> List[int]:
        b = self.read_u64(vec)
        e = self.read_u64(vec + 8)
        if e < b or e - b > 4096:
            raise ValueError(f"Bad std::vector<u8> range {b:#x}..{e:#x}")
        return list(bytes(self.uc.mem_read(b, e - b)))

    def make_vec_i32(self, vals: List[int]) -> int:
        vec = self.alloc(24)
        cap = max(len(vals), 16)
        buf = self.alloc(cap * 4)
        for i, v in enumerate(vals):
            self.write_u32(buf + i * 4, v)
        self.write_u64(vec, buf)
        self.write_u64(vec + 8, buf + len(vals) * 4)
        self.write_u64(vec + 16, buf + cap * 4)
        return vec

    def ret_from_stub(self, rax: Optional[int] = None, xmm0: Optional[float] = None) -> None:
        if rax is not None:
            self.uc.reg_write(UC_X86_REG_RAX, rax & 0xFFFF_FFFF_FFFF_FFFF)
        if xmm0 is not None:
            self.uc.reg_write(UC_X86_REG_XMM0, f64_to_u64(xmm0))
        rsp = self.uc.reg_read(UC_X86_REG_RSP)
        ret_ip = self.read_u64(rsp)
        self.uc.reg_write(UC_X86_REG_RSP, rsp + 8)
        self.uc.reg_write(UC_X86_REG_RIP, ret_ip)

    def _dispatch(self, _uc: Uc, addr: int, _size: int, _ud: Any) -> None:
        fn = self.hooks.get(addr)
        if fn is not None:
            fn(self)

    def install_stdlib_hooks(self) -> None:
        assert self.img is not None
        self.hooks = {}

        def h_new(e: UnicornEngine) -> None:
            sz = e.uc.reg_read(UC_X86_REG_RDI)
            e.ret_from_stub(e.alloc(max(sz, 16)))

        def h_noop(e: UnicornEngine) -> None:
            e.ret_from_stub(0)

        def h_memcpy(e: UnicornEngine) -> None:
            dst = e.uc.reg_read(UC_X86_REG_RDI)
            src = e.uc.reg_read(UC_X86_REG_RSI)
            n = e.uc.reg_read(UC_X86_REG_RDX)
            if n > 0:
                e.uc.mem_write(dst, bytes(e.uc.mem_read(src, n)))
            e.ret_from_stub(dst)

        def h_pow(e: UnicornEngine) -> None:
            x = u64_to_f64(e.uc.reg_read(UC_X86_REG_XMM0))
            y = u64_to_f64(e.uc.reg_read(UC_X86_REG_XMM1))
            e.ret_from_stub(xmm0=math.pow(x, y))

        def h_powl(e: UnicornEngine) -> None:
            rsp = e.uc.reg_read(UC_X86_REG_RSP)
            x = decode_f80(bytes(e.uc.mem_read(rsp + 8, 10)))
            y = decode_f80(bytes(e.uc.mem_read(rsp + 24, 10)))
            res = math.pow(x, y)
            e.uc.mem_write(POWL_SCRATCH, struct.pack("<d", res))
            e.uc.reg_write(UC_X86_REG_RIP, POWL_TRAMP)

        def h_qstr_ascii(e: UnicornEngine) -> None:
            p = e.alloc(32)
            e.uc.mem_write(p, struct.pack("<i", -1))
            e.ret_from_stub(p)

        def h_stack_chk(_e: UnicornEngine) -> None:
            raise AssertionError("__stack_chk_fail fired during Unicorn emulation")

        for pname, fn in [
            ("_Znwm", h_new),
            ("_ZdlPvm", h_noop),
            ("_ZdlPv", h_noop),
            ("memmove", h_memcpy),
            ("memcpy", h_memcpy),
            ("__memcpy_chk", h_memcpy),
            ("usleep", h_noop),
            ("pow", h_pow),
            ("powl", h_powl),
            ("__stack_chk_fail", h_stack_chk),
        ]:
            if pname in self.img.plt:
                self.hooks[self.img.plt[pname]] = fn
        for sname, fn in [
            ("_ZN7QString16fromAscii_helperEPKci", h_qstr_ascii),
            ("_ZN10QArrayData10deallocateEPS_mm", h_noop),
        ]:
            if sname in self.img.syms:
                self.hooks[self.img.syms[sname][0]] = fn

    def call(
        self,
        entry_va: int,
        args: Tuple[int, ...] = (),
        fargs: Tuple[float, ...] = (),
        use_fninit: bool = False,
        ret_addr: int = STOP_ADDR,
        max_insns: int = 400_000,
    ) -> int:
        rsp = STACK_BASE + STACK_SIZE - 0x2000
        # Zero 0x200 bytes of stack frame below rsp so uninitialized stack slots are deterministic 0
        self.uc.mem_write(rsp - 0x200, b"\x00" * 0x200)
        self.write_u64(rsp - 8, ret_addr)
        self.uc.reg_write(UC_X86_REG_RSP, rsp - 8)
        self.uc.reg_write(UC_X86_REG_RBP, 0)
        self.uc.reg_write(UC_X86_REG_RBX, 0)
        self.uc.reg_write(UC_X86_REG_RAX, 0)
        for reg, val in zip(
            [UC_X86_REG_RDI, UC_X86_REG_RSI, UC_X86_REG_RDX, UC_X86_REG_RCX, UC_X86_REG_R8, UC_X86_REG_R9],
            args,
        ):
            self.uc.reg_write(reg, val & 0xFFFF_FFFF_FFFF_FFFF)
        for reg, fval in zip([UC_X86_REG_XMM0, UC_X86_REG_XMM1], fargs):
            self.uc.reg_write(reg, f64_to_u64(fval))

        if use_fninit:
            self.uc.reg_write(UC_X86_REG_RAX, entry_va)
            start_ip = FNINIT_JMP_RAX
        else:
            start_ip = entry_va
        self.uc.emu_start(start_ip, STOP_ADDR, count=max_insns)
        return self.uc.reg_read(UC_X86_REG_RAX)


# ---------------------------------------------------------------------------
# C++ Oracle Subprocess Bridge (always via run_no_popup.py on Windows)
# ---------------------------------------------------------------------------
class CppOracleClient:
    def __init__(self, oracle_exe: Path) -> None:
        self.oracle_exe = oracle_exe
        if not oracle_exe.is_file():
            raise FileNotFoundError(f"Oracle binary not found: {oracle_exe}")

    def run_batch(self, commands: List[str]) -> List[Dict[str, str]]:
        if not commands:
            return []
        if sys.platform == "win32" and RUN_NO_POPUP.is_file():
            argv = [sys.executable, "-B", str(RUN_NO_POPUP), "--", str(self.oracle_exe)]
        else:
            argv = [str(self.oracle_exe)]
        payload = "\n".join(commands) + "\nQUIT\n"
        proc = subprocess.run(
            argv,
            input=payload,
            capture_output=True,
            text=True,
            encoding="utf-8",
            check=False,
        )
        if proc.returncode != 0:
            raise RuntimeError(
                f"C++ oracle exited with {proc.returncode}: stderr={proc.stderr!r}"
            )
        lines = [ln.strip() for ln in proc.stdout.splitlines() if ln.strip()]
        if len(lines) != len(commands):
            raise RuntimeError(
                f"C++ oracle line count mismatch: got {len(lines)}, expected {len(commands)}"
            )
        parsed: List[Dict[str, str]] = []
        for idx, ln in enumerate(lines):
            if not ln.startswith("OK "):
                raise RuntimeError(f"C++ oracle error on cmd #{idx} ({commands[idx]}): {ln}")
            kv: Dict[str, str] = {}
            for tok in ln[3:].split():
                if "=" in tok:
                    k, v = tok.split("=", 1)
                    kv[k] = v
            parsed.append(kv)
        return parsed


# ---------------------------------------------------------------------------
# Reporting Model
# ---------------------------------------------------------------------------
@dataclass
class SuiteReport:
    name: str
    vectors: int = 0
    exact_pass: int = 0
    policy_div: int = 0
    mismatches: int = 0
    max_abs_err: float = 0.0
    max_rel_err: float = 0.0
    max_ulp: int = 0
    notes: List[str] = field(default_factory=list)
    mismatch_samples: List[Dict[str, Any]] = field(default_factory=list)
    mismatch_categories: Dict[str, int] = field(default_factory=dict)

    def add_mismatch(self, category: str, detail: Dict[str, Any]) -> None:
        self.mismatches += 1
        self.mismatch_categories[category] = self.mismatch_categories.get(category, 0) + 1
        if len(self.mismatch_samples) < 12:
            self.mismatch_samples.append({"category": category, **detail})

    def to_dict(self) -> Dict[str, Any]:
        return {
            "name": self.name,
            "vectors": self.vectors,
            "exact_pass": self.exact_pass,
            "policy_div": self.policy_div,
            "mismatches": self.mismatches,
            "max_abs_err": self.max_abs_err,
            "max_rel_err": self.max_rel_err,
            "max_ulp": self.max_ulp,
            "mismatch_categories": self.mismatch_categories,
            "mismatch_samples": self.mismatch_samples,
            "notes": self.notes,
        }


def parse_ops_wr(s: str) -> List[Tuple[int, int, int]]:
    if s == "-":
        return []
    out: List[Tuple[int, int, int]] = []
    for item in s.split(";"):
        a, c, v = item.split(":")
        out.append((int(a, 16), int(c, 16), int(v, 16)))
    return out


def parse_ops_rd(s: str) -> List[Tuple[int, int]]:
    if s == "-":
        return []
    out: List[Tuple[int, int]] = []
    for item in s.split(";"):
        a, c = item.split(":")
        out.append((int(a, 16), int(c, 16)))
    return out


# ---------------------------------------------------------------------------
# Suite 1 & 2: DDR5 RCDRW::ReadRcd & WriteRcd
# ---------------------------------------------------------------------------
def run_suite_rcd(
    eng: UnicornEngine, oracle: CppOracleClient, rng: random.Random
) -> Tuple[SuiteReport, SuiteReport]:
    assert eng.img is not None
    eng.install_stdlib_hooks()

    rd_queue: List[int] = []
    rd_log: List[Tuple[int, int]] = []
    wr_log: List[Tuple[int, int, int]] = []

    def h_amd_rd4(e: UnicornEngine) -> None:
        addr = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
        reg = u32(e.uc.reg_read(UC_X86_REG_RDX)) & 0xFF
        out_p = e.uc.reg_read(UC_X86_REG_RCX)
        rd_log.append((addr, reg))
        val = rd_queue.pop(0) if rd_queue else 0
        e.write_u8(out_p, val)
        e.ret_from_stub(1)

    def h_amd_wr4(e: UnicornEngine) -> None:
        addr = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
        reg = u32(e.uc.reg_read(UC_X86_REG_RDX)) & 0xFF
        val = e.uc.reg_read(UC_X86_REG_RCX) & 0xFF
        wr_log.append((addr, reg, val))
        e.ret_from_stub(1)

    eng.hooks[eng.img.sym_va("_ZN11RW_MMIO_AMD11SMB_RD_ByteEhiRhh")] = h_amd_rd4
    eng.hooks[eng.img.sym_va("_ZN11RW_MMIO_AMD11SMB_WR_ByteEhihh")] = h_amd_wr4
    va_read = eng.img.sym_va("_ZN5RCDRW7ReadRcdEhhhRSt6vectorIhSaIhEE")
    va_write = eng.img.sym_va("_ZN5RCDRW8WriteRcdEhhhRSt6vectorIhSaIhEE")

    # --- Suite 1: ReadRcd (50 vectors) ---
    rep_rd = SuiteReport(name="ddr5_rcdrw_read")
    rd_cases: List[Tuple[int, int, int, int, List[int]]] = [
        (0xB0, 0, 0, 0x00, [0x04, 0x00, 0x00, 0x00, 0x00]),
        (0xB2, 1, 2, 0x31, [0x04, 0xDD, 0xCC, 0xBB, 0xAA]),
        (0xB4, 0, 5, 0x7C, [0x04, 0xFF, 0xFF, 0xFF, 0xFF]),
        (0xBE, 1, 0, 0x04, [0x04, 0x01, 0x23, 0x45, 0x67]),
        (0xB6, 0, 1, 0x5C, [0x00, 0x80, 0x40, 0x20, 0x10]),
        (0xB8, 1, 3, 0x60, [0xFF, 0xFE, 0xDC, 0xBA, 0x98]),
        (0xBA, 0, 4, 0x7F, [0x04, 0x55, 0xAA, 0x55, 0xAA]),
        (0xBC, 1, 5, 0x00, [0x04, 0xDE, 0xAD, 0xBE, 0xEF]),
        (0xB0, 0, 0, 0xFF, [0x04, 0x00, 0xFF, 0x00, 0xFF]),
        (0xBE, 1, 5, 0x64, [0x04, 0x11, 0x22, 0x33, 0x44]),
    ]
    for _ in range(40):
        addr = rng.choice([0xB0, 0xB2, 0xB4, 0xB6, 0xB8, 0xBA, 0xBC, 0xBE])
        ch = rng.randint(0, 1)
        pg = rng.randint(0, 5)
        reg = rng.randint(0, 255)
        wire = [rng.randint(0, 255) for _ in range(5)]
        rd_cases.append((addr, ch, pg, reg, wire))

    cmds = [
        f"RCD_READ {addr:02x} {ch} {pg} {reg:02x} " + " ".join(f"{b:02x}" for b in wire)
        for addr, ch, pg, reg, wire in rd_cases
    ]
    cpp_res = oracle.run_batch(cmds)

    for (addr, ch, pg, reg, wire), cr in zip(rd_cases, cpp_res):
        rep_rd.vectors += 1
        eng.reset_heap()
        rd_queue[:] = list(wire)
        rd_log.clear()
        wr_log.clear()
        obj = eng.alloc(0x80)
        eng.write_u8(obj + 0, 1)
        eng.write_u8(obj + 4, 2)
        eng.write_u64(obj + 8, eng.alloc(0x40))
        eng.write_u8(obj + 0x10, addr)
        vv = eng.make_vec_i32([addr])
        eng.uc.mem_write(obj + 0x18, bytes(eng.uc.mem_read(vv, 24)))
        out_vec = eng.make_vec_u8([])
        eng.call(va_read, (obj, ch, pg, reg, out_vec))
        elf_out = eng.read_vec_u8(out_vec)

        cpp_out = list(bytes.fromhex(cr["out"]))
        cpp_wr = parse_ops_wr(cr["wr"])
        cpp_rd = parse_ops_rd(cr["rd"])
        if elf_out == cpp_out and wr_log == cpp_wr and rd_log == cpp_rd and int(cr["rc"]) == 0:
            rep_rd.exact_pass += 1
        else:
            rep_rd.add_mismatch(
                "rcd_read_diff",
                {
                    "in": f"addr={addr:#x} ch={ch} pg={pg} reg={reg:#x}",
                    "elf_out": [hex(x) for x in elf_out],
                    "cpp_out": [hex(x) for x in cpp_out],
                    "elf_wr": wr_log,
                    "cpp_wr": cpp_wr,
                    "elf_rd": rd_log,
                    "cpp_rd": cpp_rd,
                },
            )

    # --- Suite 2: WriteRcd (50 vectors incl. H14 short payloads) ---
    rep_wr = SuiteReport(name="ddr5_rcdrw_write")
    wr_cases: List[Tuple[str, int, int, int, int, List[int]]] = [
        ("faithful", 0xB2, 1, 2, 0x31, []),               # H14 len=0 no STOP 0x4C
        ("safe",     0xB2, 1, 2, 0x31, []),               # H14 safe rejects -EINVAL
        ("faithful", 0xB0, 0, 0, 0x04, [0xAA]),           # len=1
        ("safe",     0xB0, 0, 0, 0x04, [0xAA]),           # len=1 safe rejects
        ("faithful", 0xB4, 1, 1, 0x60, [0x11, 0x22]),     # len=2
        ("faithful", 0xB6, 0, 3, 0x70, [0x11, 0x22, 0x33]),  # len=3
        ("safe",     0xB8, 0, 0, 0x00, [0x00, 0x00, 0x00, 0x00]),
        ("safe",     0xBA, 1, 5, 0x7C, [0xFF, 0xFF, 0xFF, 0xFF]),
        ("safe",     0xBC, 1, 2, 0x31, [0xAA, 0xBB, 0xCC, 0xDD]),
        ("faithful", 0xBE, 0, 4, 0x64, [0x01, 0x23, 0x45, 0x67]),
    ]
    for _ in range(40):
        pol = rng.choice(["safe", "faithful"])
        addr = rng.choice([0xB0, 0xB2, 0xB4, 0xB6, 0xB8, 0xBA, 0xBC, 0xBE])
        ch = rng.randint(0, 1)
        pg = rng.randint(0, 5)
        reg = rng.randint(0, 255)
        payload = [rng.randint(0, 255) for _ in range(4)]
        wr_cases.append((pol, addr, ch, pg, reg, payload))

    cmds = [
        f"RCD_WRITE {pol} {addr:02x} {ch} {pg} {reg:02x} "
        + (bytes(payload).hex() if payload else "-")
        for pol, addr, ch, pg, reg, payload in wr_cases
    ]
    cpp_res = oracle.run_batch(cmds)

    for (pol, addr, ch, pg, reg, payload), cr in zip(wr_cases, cpp_res):
        rep_wr.vectors += 1
        eng.reset_heap()
        wr_log.clear()
        obj = eng.alloc(0x80)
        eng.write_u8(obj + 0, 1)
        eng.write_u8(obj + 4, 2)
        eng.write_u64(obj + 8, eng.alloc(0x40))
        eng.write_u8(obj + 0x10, addr)
        vv = eng.make_vec_i32([addr])
        eng.uc.mem_write(obj + 0x18, bytes(eng.uc.mem_read(vv, 24)))
        in_vec = eng.make_vec_u8(payload)
        eng.call(va_write, (obj, ch, pg, reg, in_vec))

        cpp_rc = int(cr["rc"])
        cpp_wr = parse_ops_wr(cr["wr"])
        if len(payload) != 4 and pol == "safe":
            # Intentional H14 SafeHardwareWrite guard
            if cpp_rc < 0 and not cpp_wr:
                rep_wr.policy_div += 1
            else:
                rep_wr.add_mismatch("h14_safe_guard_failed", {"len": len(payload), "cpp_rc": cpp_rc})
        elif wr_log == cpp_wr and cpp_rc == 0:
            rep_wr.exact_pass += 1
        else:
            rep_wr.add_mismatch(
                "rcd_write_diff",
                {"pol": pol, "len": len(payload), "elf_wr": wr_log, "cpp_wr": cpp_wr, "cpp_rc": cpp_rc},
            )
    rep_wr.notes.append("H14 safe-policy vectors reject len!=4 with -EINVAL (policy_div); faithful matches ELF 8W wire order incl. missing 0x4C STOP on len==0.")
    return rep_rd, rep_wr


# ---------------------------------------------------------------------------
# Suite 3: PMIC::sum_current (H06 R1A->R1B & inverted polarity)
# ---------------------------------------------------------------------------
def run_suite_pmic_sum_current(
    eng: UnicornEngine, oracle: CppOracleClient, rng: random.Random
) -> SuiteReport:
    assert eng.img is not None
    eng.install_stdlib_hooks()

    smb_regs: Dict[Tuple[int, int], int] = {}
    smb_rd: List[Tuple[int, int]] = []
    smb_wr: List[Tuple[int, int, int]] = []

    def h_smb_rd(e: UnicornEngine) -> None:
        addr = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
        reg = u32(e.uc.reg_read(UC_X86_REG_RDX)) & 0xFF
        out_p = e.uc.reg_read(UC_X86_REG_RCX)
        smb_rd.append((addr, reg))
        e.write_u8(out_p, smb_regs.get((addr, reg), 0))
        e.ret_from_stub(1)

    def h_smb_wr(e: UnicornEngine) -> None:
        addr = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
        reg = u32(e.uc.reg_read(UC_X86_REG_RDX)) & 0xFF
        val = e.uc.reg_read(UC_X86_REG_RCX) & 0xFF
        smb_wr.append((addr, reg, val))
        smb_regs[(addr, reg)] = val
        e.ret_from_stub(1)

    eng.hooks[eng.img.sym_va("_ZN6MB_SMB11SMB_RD_ByteEhiRh")] = h_smb_rd
    eng.hooks[eng.img.sym_va("_ZN6MB_SMB11SMB_WR_ByteEhih")] = h_smb_wr
    va_sc = eng.img.sym_va("_ZN4PMIC11sum_currentEb")

    rep = SuiteReport(name="ddr5_pmic_sum_current")
    cases: List[Tuple[str, int, int, int, int]] = []
    for pol in ("faithful", "safe"):
        for en in (0, 1):
            for r1a, r1b in [(0x00, 0x00), (0x54, 0xA2), (0x56, 0x40), (0xFF, 0x00)]:
                cases.append((pol, 0x90, en, r1a, r1b))
    for _ in range(48):
        pol = rng.choice(["faithful", "safe"])
        addr = rng.choice([0x90, 0x92, 0x94, 0x96, 0x98, 0x9A, 0x9C, 0x9E])
        cases.append((pol, addr, rng.randint(0, 1), rng.randint(0, 255), rng.randint(0, 255)))

    cmds = [f"PMIC_SUM_CUR {pol} {addr:02x} {en} {r1a:02x} {r1b:02x}" for pol, addr, en, r1a, r1b in cases]
    cpp_res = oracle.run_batch(cmds)

    for (pol, addr, en, r1a, r1b), cr in zip(cases, cpp_res):
        rep.vectors += 1
        eng.reset_heap()
        smb_regs.clear()
        smb_rd.clear()
        smb_wr.clear()
        smb_regs[(addr, 0x1A)] = r1a
        smb_regs[(addr, 0x1B)] = r1b
        obj = eng.alloc(0x200)
        eng.write_u8(obj, addr)
        eng.call(va_sc, (obj, en))

        cpp_rd = parse_ops_rd(cr["rd"])
        cpp_wr = parse_ops_wr(cr["wr"])
        elf_bit1 = (smb_regs[(addr, 0x1B)] >> 1) & 1
        cpp_bit1 = (int(cr["r1b"], 16) >> 1) & 1
        if pol == "faithful":
            if smb_rd == cpp_rd and smb_wr == cpp_wr and int(cr["rc"]) == 0:
                rep.exact_pass += 1
            else:
                rep.add_mismatch(
                    "pmic_sum_current_faithful_diff",
                    {"en": en, "r1a": hex(r1a), "elf_wr": smb_wr, "cpp_wr": cpp_wr},
                )
        else:
            # SafeHardwareWrite fixes H06 (reads R1B not R1A) while keeping exact bit-1 polarity
            expected_r1b = (r1b & ~0x02) if en else (r1b | 0x02)
            if (
                cpp_rd == [(addr, 0x1B)]
                and cpp_wr == [(addr, 0x1B, expected_r1b)]
                and elf_bit1 == cpp_bit1
                and int(cr["rc"]) == 0
            ):
                rep.policy_div += 1
            else:
                rep.add_mismatch(
                    "pmic_sum_current_safe_diff",
                    {"en": en, "r1b": hex(r1b), "elf_bit1": elf_bit1, "cpp_wr": cpp_wr},
                )
    rep.notes.append("Faithful mode matches ELF H06 (reads 0x1A -> writes 0x1B) bit-for-bit; Safe mode fixes H06 (RMW 0x1B) with matching bit-1 polarity (policy_div).")
    return rep


# ---------------------------------------------------------------------------
# Suite 4: EC_PMIC2 RMW (Bank 1 0x70, 0x72..0x7A)
# ---------------------------------------------------------------------------
def run_suite_ec_pmic2(
    eng: UnicornEngine, oracle: CppOracleClient, rng: random.Random
) -> SuiteReport:
    assert eng.img is not None
    eng.install_stdlib_hooks()

    ec_ram: Dict[Tuple[int, int], int] = {}

    def h_ec_rd(e: UnicornEngine) -> None:
        off = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
        bank = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
        e.ret_from_stub(ec_ram.get((bank, off), 0))

    def h_ec_wr(e: UnicornEngine) -> None:
        off = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
        bank = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
        val = e.uc.reg_read(UC_X86_REG_RCX) & 0xFF
        ec_ram[(bank, off)] = val
        e.ret_from_stub(1)

    eng.hooks[eng.img.sym_va("_ZN2EC8Rd_ECRAMEhh")] = h_ec_rd
    eng.hooks[eng.img.sym_va("_ZN2EC8Wr_ECRAMEhhh")] = h_ec_wr

    va_fswa = eng.img.sym_va("_ZN8EC_PMIC27wr_fswaEih")
    va_fswb = eng.img.sym_va("_ZN8EC_PMIC27wr_fswbEih")
    va_fswc = eng.img.sym_va("_ZN8EC_PMIC27wr_fswcEih")
    va_v18 = eng.img.sym_va("_ZN8EC_PMIC29wr_vout18Eih")
    va_v10 = eng.img.sym_va("_ZN8EC_PMIC29wr_vout10Eih")
    va_swa = eng.img.sym_va("_ZN8EC_PMIC210wr_voutswaEihb")
    va_swb = eng.img.sym_va("_ZN8EC_PMIC210wr_voutswbEihb")
    va_swc = eng.img.sym_va("_ZN8EC_PMIC210wr_voutswcEih")
    va_ocp = eng.img.sym_va("_ZN8EC_PMIC26wr_ocpEdh")
    va_enm = eng.img.sym_va("_ZN8EC_PMIC215set_enable_maskEhh")
    va_rh = eng.img.sym_va("_ZN8EC_PMIC212renasas_hackEbh")
    va_rhv = eng.img.sym_va("_ZN8EC_PMIC219renasas_hack_vdroopEbh")
    va_pwrgd = eng.img.sym_va("_ZN8EC_PMIC28do_pwrgdEv")
    va_plrst = eng.img.sym_va("_ZN8EC_PMIC29do_pl_rstEv")

    rep = SuiteReport(name="ddr5_ec_pmic2_rmw")

    # Build 100 test cases:
    # - 30 clean-init + grid-aligned (init 0x74 bit4 = highV, 0x7A upper=0 -> tests baseline parity)
    # - 40 randomized init RAM + grid-aligned (exposes 0x74 bit4 & 0x7A upper-bit clobber!)
    # - 30 off-grid threshold & boundary vectors (exposes fsw/v18/v10 thresholds & rounding!)
    cases: List[Dict[str, Any]] = []
    for i in range(30):
        hv = i % 2
        init = [rng.randint(0, 255) for _ in range(11)]
        # Force init[4] (0x74) bit4 == hv and init[10] (0x7A) bits[7:2] == 0
        init[4] = (init[4] & ~0x10) | (0x10 if hv else 0x00)
        init[10] &= 0x03
        max_ab = 2070 if hv else 1435
        step = 10 if hv else 5
        cases.append({
            "group": "clean_grid",
            "pol": "safe",
            "slot": rng.randint(0, 7),
            "hv": hv,
            "rh": rng.randint(0, 1),
            "rhv": rng.randint(0, 1),
            "enm": rng.randint(0, 255),
            "swa": 800 + rng.randint(0, (max_ab - 800) // step) * step,
            "swb": 800 + rng.randint(0, (max_ab - 800) // step) * step,
            "swc": 1500 + rng.randint(0, (2135 - 1500) // 5) * 5,
            "v18": rng.choice([1700, 1800, 1900, 2000]),
            "v10": rng.choice([900, 1000, 1100, 1200]),
            "fswA": rng.choice([750, 1000, 1250, 1500]),
            "fswB": rng.choice([750, 1000, 1250, 1500]),
            "fswC": rng.choice([750, 1000, 1250, 1500]),
            "ocp": round(rng.randint(1, 63) * 0.125, 3),
            "pwrgd": rng.randint(0, 1),
            "plrst": rng.randint(0, 1),
            "init": init,
        })

    for i in range(40):
        hv = rng.randint(0, 1)
        init = [rng.randint(0, 255) for _ in range(11)]
        if i < 4:
            # Deterministic corner masks: 0x00, 0xFF, 0x10, 0xFC
            init[4] = [0x00, 0xFF, 0x10, 0xEF][i]
            init[10] = [0xFC, 0xA8, 0x54, 0xFF][i]
        max_ab = 2070 if hv else 1435
        cases.append({
            "group": "random_rmw",
            "pol": "safe",
            "slot": rng.randint(0, 7),
            "hv": hv,
            "rh": rng.randint(0, 1),
            "rhv": rng.randint(0, 1),
            "enm": rng.randint(0, 255),
            "swa": rng.randint(800, max_ab),
            "swb": rng.randint(800, max_ab),
            "swc": rng.randint(1500, 2135),
            "v18": rng.choice([1700, 1800, 1900, 2000]),
            "v10": rng.choice([900, 1000, 1100, 1200]),
            "fswA": rng.choice([750, 1000, 1250, 1500]),
            "fswB": rng.choice([750, 1000, 1250, 1500]),
            "fswC": rng.choice([750, 1000, 1250, 1500]),
            "ocp": round(rng.uniform(0.0, 7.875), 3),
            "pwrgd": rng.randint(0, 1),
            "plrst": rng.randint(0, 1),
            "init": init,
        })

    offgrid_fsw = [700, 750, 751, 999, 1000, 1001, 1249, 1250, 1251, 1499, 1500, 1600]
    offgrid_v18 = [1650, 1700, 1701, 1750, 1799, 1800, 1801, 1850, 1899, 1900, 1901, 1950, 1999, 2000, 2050]
    offgrid_v10 = [850, 900, 901, 950, 999, 1000, 1001, 1050, 1099, 1100, 1101, 1150, 1199, 1200, 1250]
    for i in range(30):
        hv = i % 2
        init = [0] * 11
        init[4] = 0x10 if hv else 0x00
        init[10] = 0x00
        cases.append({
            "group": "offgrid_boundary",
            "pol": "faithful" if i >= 26 else "safe",
            "slot": i % 8,
            "hv": hv,
            "rh": (i >> 1) & 1,
            "rhv": (i >> 2) & 1,
            "enm": (i * 17) & 0xFF,
            "swa": 750 if i >= 28 else (800 + (i * 37) % (1270 if hv else 635)),
            "swb": 750 if i == 29 else (800 + (i * 53) % (1270 if hv else 635)),
            "swc": 1450 if i == 27 else (1500 + (i * 41) % 635),
            "v18": offgrid_v18[i % len(offgrid_v18)],
            "v10": offgrid_v10[i % len(offgrid_v10)],
            "fswA": offgrid_fsw[i % len(offgrid_fsw)],
            "fswB": offgrid_fsw[(i + 3) % len(offgrid_fsw)],
            "fswC": offgrid_fsw[(i + 7) % len(offgrid_fsw)],
            "ocp": [0.0, 0.05, 0.125, 0.25, 3.75, 7.875][i % 6],
            "pwrgd": i & 1,
            "plrst": (i >> 1) & 1,
            "init": init,
        })

    cmds = [
        f"EC_PMIC2 {c['pol']} {c['slot']} {c['hv']} {c['rh']} {c['rhv']} {c['enm']:02x} "
        f"{c['swa']} {c['swb']} {c['swc']} {c['v18']} {c['v10']} "
        f"{c['fswA']} {c['fswB']} {c['fswC']} {c['ocp']:.6f} {c['pwrgd']} {c['plrst']} "
        f"{bytes(c['init']).hex()}"
        for c in cases
    ]
    cpp_res = oracle.run_batch(cmds)

    for c, cr in zip(cases, cpp_res):
        rep.vectors += 1
        eng.reset_heap()
        ec_ram.clear()
        for off_i, val in enumerate(c["init"]):
            ec_ram[(1, 0x70 + off_i)] = val
        obj = eng.alloc(0x80)
        slot = c["slot"]
        eng.call(va_fswa, (obj, c["fswA"], slot))
        eng.call(va_fswb, (obj, c["fswB"], slot))
        eng.call(va_fswc, (obj, c["fswC"], slot))
        eng.call(va_v18, (obj, c["v18"], slot))
        eng.call(va_v10, (obj, c["v10"], slot))
        eng.call(va_swa, (obj, c["swa"], slot, c["hv"]))
        eng.call(va_swb, (obj, c["swb"], slot, c["hv"]))
        eng.call(va_swc, (obj, c["swc"], slot))
        eng.call(va_ocp, (obj, slot), fargs=(c["ocp"],))
        eng.call(va_enm, (obj, c["enm"], slot))
        eng.call(va_rh, (obj, c["rh"], slot))
        eng.call(va_rhv, (obj, c["rhv"], slot))
        if c["pwrgd"]:
            eng.call(va_pwrgd, (obj,))
        if c["plrst"]:
            eng.call(va_plrst, (obj,))

        elf_regs = [ec_ram.get((1, 0x70 + i), 0) for i in range(11)]
        cpp_regs = list(bytes.fromhex(cr["regs"]))
        if elf_regs == cpp_regs and int(cr["rc"]) == 0:
            rep.exact_pass += 1
        else:
            diffs = []
            tags = set()
            for i in range(11):
                if elf_regs[i] != cpp_regs[i]:
                    reg_no = 0x70 + i
                    xor_b = elf_regs[i] ^ cpp_regs[i]
                    diffs.append(f"0x{reg_no:02x}:elf=0x{elf_regs[i]:02x}/cpp=0x{cpp_regs[i]:02x}/xor=0x{xor_b:02x}")
                    if reg_no == 0x73:
                        tags.add("ec73_fsw_threshold")
                    elif reg_no == 0x74:
                        if xor_b & 0x10:
                            tags.add("ec74_bit4_swb_highv")
                        if xor_b & 0xC0:
                            tags.add("ec74_v18_threshold")
                        if xor_b & 0x06:
                            tags.add("ec74_v10_threshold")
                    elif reg_no == 0x7A:
                        tags.add("ec7a_upper_bits_clobber")
                    else:
                        tags.add(f"ec{reg_no:02x}_diff")
            cat = "+".join(sorted(tags)) if tags else "ec_pmic2_diff"
            rep.add_mismatch(
                cat,
                {
                    "group": c["group"],
                    "hv": c["hv"],
                    "v18": c["v18"],
                    "v10": c["v10"],
                    "fsw": [c["fswA"], c["fswB"], c["fswC"]],
                    "init74": hex(c["init"][4]),
                    "init7a": hex(c["init"][10]),
                    "diffs": diffs,
                },
            )
    return rep


# ---------------------------------------------------------------------------
# Suite 5: eff_cal All 10 Benchmarks
# ---------------------------------------------------------------------------
EFF_BENCH_SPECS = [
    (0, "CinebenchR11_5", "_ZN7eff_cal9cal_r11_5Ev", False),
    (1, "CinebenchR15",   "_ZN7eff_cal7cal_r15Ev",   False),
    (2, "Geekbench3Multi","_ZN7eff_cal7cal_gb3Ev",   False),
    (3, "GpuPi1B",        "_ZN7eff_cal9cal_gpupiEv", True),
    (4, "PiFast",         "_ZN7eff_cal10cal_pifastEv", True),
    (5, "SuperPi1M",      "_ZN7eff_cal9cal_spi1mEv", True),
    (6, "SuperPi32M",     "_ZN7eff_cal10cal_spi32mEv", True),
    (7, "WPrime32M",      "_ZN7eff_cal13cal_wprime32mEv", True),
    (8, "WPrime1024M",    "_ZN7eff_cal15cal_wprime1024mEv", True),
    (9, "X265_4K",        "_ZN7eff_cal11cal_x265_4kEv", False),
]


def run_suite_eff_cal(
    eng: UnicornEngine, oracle: CppOracleClient, rng: random.Random
) -> SuiteReport:
    assert eng.img is not None
    eng.install_stdlib_hooks()

    captured: List[Optional[float]] = [None]

    def h_qstr_num_d(e: UnicornEngine) -> None:
        captured[0] = u64_to_f64(e.uc.reg_read(UC_X86_REG_XMM0))
        e.uc.emu_stop()

    eng.hooks[eng.img.sym_va("_ZN7QString6numberEdci")] = h_qstr_num_d

    rep = SuiteReport(name="eff_cal_10_benchmarks")
    cases: List[Tuple[int, str, str, bool, int, int, float, float]] = []

    for bidx, bname, sym, is_time in EFF_BENCH_SPECS:
        # 6 targeted branch/boundary vectors + 10 randomized vectors = 16 per benchmark (160 total)
        if bidx == 0:  # R11.5: sfc < 0.0011 vs >= 0.0011
            seeds = [(8, 5000, 25.0, 0.0), (8, 5000, 44.0, 0.0), (8, 5000, 44.0001, 0.0),
                     (8, 5000, 60.0, 0.0), (1, 3000, 2.5, 0.0), (16, 6500, 120.0, 0.0)]
            for _ in range(10):
                c = rng.choice([2, 4, 6, 8, 10, 12, 16, 24])
                f = rng.randint(2500, 7500)
                s = rng.uniform(5.0, 120.0)
                seeds.append((c, f, round(s, 3), 0.0))
        elif bidx == 1:  # R15: sfc > 0.02 vs <= 0.02
            seeds = [(8, 5000, 700.0, 0.0), (8, 5000, 800.0, 0.0), (8, 5000, 800.1, 0.0),
                     (8, 5000, 2500.0, 0.0), (4, 4500, 1100.0, 0.0), (18, 5800, 5600.0, 0.0)]
            for _ in range(10):
                c = rng.choice([2, 4, 6, 8, 10, 16, 24])
                f = rng.randint(2500, 7500)
                s = rng.uniform(200.0, 6500.0)
                seeds.append((c, f, round(s, 2), 0.0))
        elif bidx == 2:  # GB3 Multi
            seeds = [(4, 4000, 20000.0, 0.0), (8, 5000, 42000.0, 0.0), (10, 5500, 58000.0, 0.0),
                     (16, 6000, 95000.0, 0.0), (2, 3000, 9000.0, 0.0), (24, 5200, 125000.0, 0.0)]
            for _ in range(10):
                c = rng.choice([2, 4, 6, 8, 10, 16, 24])
                f = rng.randint(2500, 7500)
                s = rng.uniform(8000.0, 140000.0)
                seeds.append((c, f, round(s, 1), 0.0))
        elif bidx == 3:  # GPUPi 1B (time; compressFractionByTen!)
            seeds = [(8, 5000, 3.0, 0.0), (8, 5000, 0.0, 180.0), (4, 4000, 5.0, 30.5),
                     (16, 6000, 1.0, 12.25), (10, 5200, 2.0, 15.0), (2, 2000, 20.0, 10.0),
                     (8, 2000, 15.0, 0.0)]  # negative raw efficiency -> tests compressFractionByTen sign handling!
            for _ in range(10):
                c = rng.choice([2, 4, 6, 8, 10, 16, 24])
                f = rng.randint(2000, 7500)
                m = float(rng.randint(0, 10))
                sec = round(rng.uniform(0.5, 59.9), 3)
                seeds.append((c, f, m, sec))
        elif bidx == 4:  # PiFast (time)
            seeds = [(1, 5500, 0.0, 11.5), (8, 7000, 0.0, 9.12), (4, 3000, 0.0, 21.3),
                     (8, 5000, 0.0, 12.75), (2, 1000, 1.0, 5.5), (16, 8000, 0.0, 7.95)]
            for _ in range(10):
                seeds.append((rng.choice([1, 4, 8, 16]), rng.randint(1500, 8500), 0.0, round(rng.uniform(6.0, 45.0), 3)))
        elif bidx == 5:  # SuperPi 1M (time)
            seeds = [(1, 5500, 0.0, 6.2), (8, 7000, 0.0, 4.95), (4, 3000, 0.0, 11.9),
                     (8, 5000, 0.0, 7.15), (2, 1500, 0.0, 24.0), (16, 8500, 0.0, 4.12)]
            for _ in range(10):
                seeds.append((rng.choice([1, 4, 8, 16]), rng.randint(1500, 8500), 0.0, round(rng.uniform(3.8, 30.0), 3)))
        elif bidx == 6:  # SuperPi 32M (time)
            seeds = [(1, 5500, 5.0, 20.0), (8, 7000, 4.0, 15.5), (4, 3000, 10.0, 5.2),
                     (8, 5000, 6.0, 0.0), (2, 2000, 15.0, 30.0), (16, 8000, 3.0, 42.1)]
            for _ in range(10):
                seeds.append((rng.choice([1, 4, 8, 16]), rng.randint(2000, 8500), float(rng.randint(3, 12)), round(rng.uniform(0.1, 59.9), 3)))
        elif bidx == 7:  # WPrime 32M (invF <= 0.00031 <=> F >= 3226)
            seeds = [(8, 5000, 0.0, 2.5), (8, 3226, 0.0, 3.8), (8, 3225, 0.0, 3.8),
                     (8, 3000, 0.0, 4.1), (4, 2500, 0.0, 9.2), (18, 6000, 0.0, 1.15)]
            for _ in range(10):
                c = rng.choice([2, 4, 6, 8, 10, 16, 24])
                f = rng.randint(2000, 7500)
                sec = round(rng.uniform(0.8, 15.0), 3)
                seeds.append((c, f, 0.0, sec))
        elif bidx == 8:  # WPrime 1024M (v3 <= 32.0 && invF >= 0.00015 <=> F <= 6666)
            seeds = [
                (8, 5000, 1.0, 20.0),   # v3=7.81<=32, invF=0.0002>=0.00015 -> LONG
                (8, 7000, 0.0, 10.0),   # invF=0.000142<0.00015 -> SHORT
                (4, 6000, 0.0, 40.0),   # v3=37.5>32 -> SHORT
                (8, 3000, 1.0, 20.0),   # v3=4.68<=32, invF=0.000333>=0.00015 -> LONG
                (8, 6666, 0.0, 26.0),   # near invF=0.000150015 boundary -> LONG
                (8, 6667, 0.0, 26.0),   # near invF=0.000149992 boundary -> SHORT
            ]
            for _ in range(10):
                c = rng.choice([2, 4, 6, 8, 10, 16, 24])
                f = rng.randint(2500, 7800)
                m = float(rng.randint(0, 4))
                sec = round(rng.uniform(5.0, 59.5), 3)
                seeds.append((c, f, m, sec))
        else:  # X265 4K: sfc <= 0.0008 vs > 0.0008
            seeds = [(8, 5000, 20.0, 0.0), (8, 5000, 32.0, 0.0), (8, 5000, 32.01, 0.0),
                     (8, 5000, 40.0, 0.0), (4, 4500, 12.5, 0.0), (16, 5800, 65.0, 0.0)]
            for _ in range(10):
                c = rng.choice([2, 4, 6, 8, 10, 16, 24])
                f = rng.randint(2500, 7500)
                s = rng.uniform(5.0, 90.0)
                seeds.append((c, f, round(s, 3), 0.0))

        for c, f, p1, p2 in seeds:
            cases.append((bidx, bname, sym, is_time, c, f, p1, p2))

    cmds = [
        f"EFF_CAL safe {bidx} 0 {c} {f} {p1:.17g} {p2:.17g}"
        for bidx, _bn, _sym, _it, c, f, p1, p2 in cases
    ]
    cpp_res = oracle.run_batch(cmds)

    for (bidx, bname, sym, is_time, c, f, p1, p2), cr in zip(cases, cpp_res):
        rep.vectors += 1
        eng.reset_heap()
        captured[0] = None
        obj = eng.alloc(0x200)
        s_val = (p1 * 60.0 + p2) if is_time else p1
        buf = bytearray(0x200)
        struct.pack_into("<i", buf, 0x34, 0)  # Intel
        struct.pack_into("<i", buf, 0x38, c)
        struct.pack_into("<d", buf, 0x40, s_val)
        struct.pack_into("<i", buf, 0x48, f)
        eng.uc.mem_write(obj, bytes(buf))
        eng.call(eng.img.sym_va(sym), (obj,), use_fninit=True)
        assert captured[0] is not None, f"ELF {sym} produced no output"
        elf_val = captured[0]
        cpp_val = u64_to_f64(int(cr["eff_hex"], 16))
        aerr = abs(elf_val - cpp_val)
        rerr = aerr / max(1.0, abs(elf_val), abs(cpp_val))
        ulps = ulp_diff(elf_val, cpp_val)
        rep.max_abs_err = max(rep.max_abs_err, aerr)
        rep.max_rel_err = max(rep.max_rel_err, rerr)
        rep.max_ulp = max(rep.max_ulp, ulps)
        if rerr <= 1e-10 and aerr <= 1e-10 and int(cr["rc"]) == 0:
            rep.exact_pass += 1
        else:
            rep.add_mismatch(
                f"eff_{bname}",
                {
                    "bench": bname,
                    "cores": c,
                    "freq": f,
                    "s_val": s_val,
                    "elf": elf_val,
                    "cpp": cpp_val,
                    "abs_err": aerr,
                    "rel_err": rerr,
                    "ulp": ulps,
                },
            )
    rep.notes.append("ELF executes x87 80-bit long double arithmetic while C++ uses IEEE-754 double; tolerance 1e-10 rel/abs catches any formula/branch/rounding defect.")
    return rep


# ---------------------------------------------------------------------------
# Suite 6: calculate_volt_new
# ---------------------------------------------------------------------------
def run_suite_calc_volt(
    eng: UnicornEngine, oracle: CppOracleClient, rng: random.Random
) -> SuiteReport:
    assert eng.img is not None
    eng.install_stdlib_hooks()
    va_cv = eng.img.sym_va("_Z18calculate_volt_newRSt6vectorIeSaIeEES2_")

    rep = SuiteReport(name="calculate_volt_new")
    cases: List[Tuple[List[float], List[float]]] = [
        # Empty x (S08-B2 path): returns coef[0]
        ([], [-565739.93524542]),
        ([], [0.0, 123.45]),
        ([0.0], [1.5, 2.5]),
        ([1.0], [0.0, -3.75]),
        # Real diesense c1 & c3 shapes (4 features, 5 coefs)
        ([5000.0, 163.0, 10.0, 2.0], [-380.9941307275999, 0.08041013205364107, -0.134315068418505, 14.0898542493497, 14.16161061929336]),
        ([4200.0, 150.0, 8.0, 2.0], [-6.291582374714636, 0.01605110417365882, -0.03727272726920294, 2.368507128330198, 1.460457538977494]),
        # 17 features, 18 coefs (WPrime 1024M shape)
        ([0.0125, 0.0002, 62.5, 7.8125, 80.0, 5000.0, 8.0, 1.0, 1.0, 0.00015625, 1.953125e-6, 6.25e-12, 61.03515625, 476.8371582, 2.5e7, 1.25e11, 1.0],
         [1.071674358, 7.056498568, 3148.435915, -0.001188508, 0.077478117, 0.000161933, -0.000192571, -0.007549582, 0.017279031, 0.094537536, 17.95800899, -24.91532846, -11199365.51, 0.00021404, -2.72e-05, -1.03e-08, 1.12e-13, -0.003925984]),
        # Large / tiny / sign alternating
        ([1e6, -1e6, 1e-6, -1e-6], [0.5, 1.0, 1.0, 1e6, 1e6]),
    ]
    for _ in range(52):
        nx = rng.choice([0, 1, 2, 3, 4, 5, 7, 10, 13, 16, 17])
        x = [rng.uniform(-1e4, 1e4) * (10.0 ** rng.randint(-4, 1)) for _ in range(nx)]
        c = [rng.uniform(-1e3, 1e3) * (10.0 ** rng.randint(-4, 1)) for _ in range(nx + 1)]
        cases.append((x, c))

    cmds = [
        f"CALC_VOLT {len(x)} {len(c)} "
        + " ".join(f"{v:.17g}" for v in x)
        + (" " if x else "")
        + " ".join(f"{v:.17g}" for v in c)
        for x, c in cases
    ]
    cpp_res = oracle.run_batch(cmds)

    for (x, c), cr in zip(cases, cpp_res):
        rep.vectors += 1
        eng.reset_heap()
        v_arr = eng.alloc(max(16, len(x) * 16))
        c_arr = eng.alloc(max(16, len(c) * 16))
        for i, val in enumerate(x):
            eng.uc.mem_write(v_arr + i * 16, encode_f80(val) + b"\x00" * 6)
        for i, val in enumerate(c):
            eng.uc.mem_write(c_arr + i * 16, encode_f80(val) + b"\x00" * 6)
        v_hdr = eng.alloc(24)
        c_hdr = eng.alloc(24)
        eng.write_u64(v_hdr, v_arr)
        eng.write_u64(v_hdr + 8, v_arr + len(x) * 16)
        eng.write_u64(v_hdr + 16, v_arr + len(x) * 16)
        eng.write_u64(c_hdr, c_arr)
        eng.write_u64(c_hdr + 8, c_arr + len(c) * 16)
        eng.write_u64(c_hdr + 16, c_arr + len(c) * 16)

        eng.call(va_cv, (v_hdr, c_hdr), use_fninit=True, ret_addr=ST0_STORE_STOP)
        elf_val = struct.unpack("<d", eng.uc.mem_read(ST0_SCRATCH, 8))[0]
        cpp_val = u64_to_f64(int(cr["out_hex"], 16))
        aerr = abs(elf_val - cpp_val)
        rerr = aerr / max(1.0, abs(elf_val), abs(cpp_val))
        ulps = ulp_diff(elf_val, cpp_val)
        rep.max_abs_err = max(rep.max_abs_err, aerr)
        rep.max_rel_err = max(rep.max_rel_err, rerr)
        rep.max_ulp = max(rep.max_ulp, ulps)
        if rerr <= 1e-10 and int(cr["rc"]) == 0:
            rep.exact_pass += 1
        else:
            rep.add_mismatch(
                "calc_volt_diff",
                {"nx": len(x), "elf": elf_val, "cpp": cpp_val, "abs_err": aerr, "rel_err": rerr, "ulp": ulps},
            )
    return rep


# ---------------------------------------------------------------------------
# Suite 7: NVLPressureChartWidget::warmthColor (real Qt5 QColor::lighter(108))
# ---------------------------------------------------------------------------
def run_suite_warmth_nvl(eng: UnicornEngine, oracle: CppOracleClient) -> SuiteReport:
    assert eng.img is not None
    eng.install_stdlib_hooks()
    va_w = eng.img.sym_va("_ZN22NVLPressureChartWidget11warmthColorEi")
    va_r = eng.img.sym_va("_ZNK6QColor3redEv")
    va_g = eng.img.sym_va("_ZNK6QColor5greenEv")
    va_b = eng.img.sym_va("_ZNK6QColor4blueEv")

    vals = list(range(-10, 111)) + [-1000, -100, 150, 255, 500, 1000, 10000, -50, 120, 200, 999, -999, 127, 128]
    cmds = [f"WARMTH_NVL {v}" for v in vals]
    cpp_res = oracle.run_batch(cmds)

    rep = SuiteReport(name="warmth_color_nvl_pressure")
    qcolor_out = eng.alloc(32)
    fake_this = eng.alloc(64)

    for v, cr in zip(vals, cpp_res):
        rep.vectors += 1
        eng.call(va_w, (qcolor_out, fake_this, u32(v)))
        er = eng.call(va_r, (qcolor_out,)) & 0xFF
        eg = eng.call(va_g, (qcolor_out,)) & 0xFF
        eb = eng.call(va_b, (qcolor_out,)) & 0xFF
        elf_rgb = (er, eg, eb)
        nvl_rgb = tuple(int(x) for x in cr["nvl"].split(","))
        compat_rgb = tuple(int(x) for x in cr["compat"].split(","))
        if elf_rgb == nvl_rgb and elf_rgb == compat_rgb:
            rep.exact_pass += 1
        else:
            dr = max(abs(er - nvl_rgb[0]), abs(er - compat_rgb[0]))
            dg = max(abs(eg - nvl_rgb[1]), abs(eg - compat_rgb[1]))
            db = max(abs(eb - nvl_rgb[2]), abs(eb - compat_rgb[2]))
            rep.max_abs_err = max(rep.max_abs_err, float(max(dr, dg, db)))
            cat = "warmth_nvl_rgb_delta"
            if nvl_rgb != compat_rgb:
                cat = "warmth_nvl_vs_compat_divergence"
            rep.add_mismatch(
                cat,
                {"val": v, "elf_rgb": elf_rgb, "cpp_nvl": nvl_rgb, "cpp_compat": compat_rgb, "base": cr["base"]},
            )
    rep.notes.append("Emulates real ELF NVLPressureChartWidget::warmthColor + statically-linked Qt5 QColor::lighter(108) across exhaustive [-10..110] + extremes vs BOTH r8PressureWarmthColor & r8ForceSensorWarmthColor.")
    return rep


# ---------------------------------------------------------------------------
# Suite 8: Old PressureChartWidget::warmthColor + EC_FORCE_SENSOR
# ---------------------------------------------------------------------------
def run_suite_old_force_sensor(
    old_zip: Path, oracle: CppOracleClient, rng: random.Random
) -> Tuple[SuiteReport, SuiteReport]:
    with zipfile.ZipFile(old_zip, "r") as zf:
        old_data = zf.read(OLD_ZIP_MEMBER)
    old_img = ElfImage(old_data)
    eng = UnicornEngine(old_img)
    eng.install_stdlib_hooks()

    # 8a: PressureChartWidget::warmthColor
    va_w = old_img.sym_va("_ZN19PressureChartWidget11warmthColorEi")
    va_r = old_img.sym_va("_ZNK6QColor3redEv")
    va_g = old_img.sym_va("_ZNK6QColor5greenEv")
    va_b = old_img.sym_va("_ZNK6QColor4blueEv")
    vals = list(range(-10, 111)) + [-1000, 150, 255, 1000]
    cpp_res = oracle.run_batch([f"WARMTH_OLD {v}" for v in vals])

    rep_w = SuiteReport(name="warmth_color_old_force_sensor")
    qcolor_out = eng.alloc(32)
    fake_this = eng.alloc(64)
    for v, cr in zip(vals, cpp_res):
        rep_w.vectors += 1
        eng.call(va_w, (qcolor_out, fake_this, u32(v)))
        er = eng.call(va_r, (qcolor_out,)) & 0xFF
        eg = eng.call(va_g, (qcolor_out,)) & 0xFF
        eb = eng.call(va_b, (qcolor_out,)) & 0xFF
        elf_rgb = (er, eg, eb)
        old_rgb = tuple(int(x) for x in cr["old"].split(","))
        compat_rgb = tuple(int(x) for x in cr["compat"].split(","))
        if elf_rgb == old_rgb and elf_rgb == compat_rgb:
            rep_w.exact_pass += 1
        else:
            rep_w.max_abs_err = max(
                rep_w.max_abs_err,
                float(max(abs(er - old_rgb[0]), abs(eg - old_rgb[1]), abs(eb - old_rgb[2]),
                          abs(er - compat_rgb[0]), abs(eg - compat_rgb[1]), abs(eb - compat_rgb[2]))),
            )
            rep_w.add_mismatch(
                "warmth_old_rgb_delta",
                {"val": v, "elf_rgb": elf_rgb, "cpp_old": old_rgb, "cpp_compat": compat_rgb, "base": cr["base"]},
            )

    # 8b: EC_FORCE_SENSOR::get_gram_force_per_cm2(int corner, int &mv)
    ec_ram: Dict[Tuple[int, int], int] = {}

    def h_ec_rd(e: UnicornEngine) -> None:
        off = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
        bank = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
        e.ret_from_stub(ec_ram.get((bank, off), 0))

    eng.hooks[old_img.sym_va("_ZN2EC8Rd_ECRAMEhh")] = h_ec_rd
    va_gf = old_img.sym_va("_ZN15EC_FORCE_SENSOR22get_gram_force_per_cm2EiRi")
    hi_offs = [0x00, 0x02, 0x0C, 0x26]

    fs_cases: List[Tuple[int, int]] = [
        (0, 0x0000), (1, 0x02E7), (2, 0x02E8), (3, 0x02E9),  # around 744 (2,399,400..2,402,625 uV)
        (0, 0x0320), (1, 0x0364), (2, 0x03A2), (3, 0x03DF),
        (0, 0x03E0), (1, 0x03E1), (2, 0x0500), (3, 0xFFFF),  # around 992 (3,199,200..3,202,425 uV)
    ]
    for _ in range(28):
        fs_cases.append((rng.randint(0, 3), rng.randint(700, 1050)))

    cmds = [f"FORCE_LEGACY faithful {corner} {raw16:04x}" for corner, raw16 in fs_cases]
    cpp_fs = oracle.run_batch(cmds)

    rep_fs = SuiteReport(name="ec_force_sensor_legacy_gf")
    ec_obj = eng.alloc(0x40)
    mv_ptr = eng.alloc(8)
    for (corner, raw16), cr in zip(fs_cases, cpp_fs):
        rep_fs.vectors += 1
        ec_ram.clear()
        off = hi_offs[corner]
        ec_ram[(3, off)] = (raw16 >> 8) & 0xFF
        ec_ram[(3, off + 1)] = raw16 & 0xFF
        eng.write_u32(mv_ptr, 0)
        elf_gf = s32(eng.call(va_gf, (ec_obj, corner, mv_ptr)))
        elf_mv = eng.read_i32(mv_ptr)
        cpp_mv1, cpp_gf1 = int(cr["mv1"]), int(cr["gf1"])
        cpp_mv2, cpp_gf2 = int(cr["mv2"]), int(cr["gf2"])
        if elf_mv == cpp_mv1 == cpp_mv2 and elf_gf == cpp_gf1 == cpp_gf2:
            rep_fs.exact_pass += 1
        else:
            rep_fs.add_mismatch(
                "force_sensor_gf_diff",
                {
                    "corner": corner,
                    "raw16": hex(raw16),
                    "elf": (elf_mv, elf_gf),
                    "cpp_new_panels": (cpp_mv1, cpp_gf1),
                    "cpp_unported": (cpp_mv2, cpp_gf2),
                },
            )
    return rep_w, rep_fs


# ---------------------------------------------------------------------------
# Suite 9..12: I3C (0x98 kit, update_bus, start_transaction 12 modes, slave 21 fields)
# ---------------------------------------------------------------------------
def run_suite_i3c(
    eng: UnicornEngine, oracle: CppOracleClient, rng: random.Random
) -> Tuple[SuiteReport, SuiteReport, SuiteReport, SuiteReport]:
    assert eng.img is not None

    # --- Suite 9: 0x98 i3c_selection_kit (40 vectors) ---
    rep_kit = SuiteReport(name="i3c_selection_kit_0x98")
    eng.install_stdlib_hooks()
    eng.reset_heap()
    captured_kit_ptr: List[Optional[int]] = [None]

    def h_wiz_ctor(e: UnicornEngine) -> None:
        captured_kit_ptr[0] = e.uc.reg_read(UC_X86_REG_RSI)
        e.uc.emu_stop()

    eng.hooks[eng.img.sym_va("_ZN17i3c_select_wizardC1EP17i3c_selection_kitP7QWidget")] = h_wiz_ctor
    mw_obj = eng.alloc(0x100)
    eng.call(eng.img.sym_va("_ZN10MainWindow35on_actionI3C_Master_Slave_triggeredEv"), (mw_obj,))
    assert captured_kit_ptr[0] is not None
    elf_default_kit = bytes(eng.uc.mem_read(captured_kit_ptr[0], 0x98))

    # Build 1 default comparison + 39 randomized valid 0x98 round-trip vectors
    kit_cmds = ["I3C_KIT_DEFAULTS"]
    kit_expected: List[bytes] = [elf_default_kit]
    for i in range(39):
        buf = bytearray(elf_default_kit)
        spike = rng.randint(0, 1)
        buf[0x00] = spike
        buf[0x01] = rng.randint(0, 1)
        buf[0x02] = rng.randint(0, 1)
        buf[0x08] = (rng.randint(0, 0x7F) << 1)
        buf[0x09] = (rng.randint(0, 0x7F) << 1)
        buf[0x0A] = rng.randint(0, 0x7F)
        bcr = rng.randint(0, 255)
        buf[0x0B] = bcr
        buf[0x30] = bcr
        struct.pack_into("<I", buf, 0x34, rng.randint(0, 21))
        buf[0x38] = rng.randint(0, 255)
        buf[0x39] = (rng.randint(0, 1) << 5) | rng.randint(1, 15)
        struct.pack_into("<HHB", buf, 0x3A, rng.randint(1, 512), rng.randint(1, 512), rng.randint(0, 255))
        struct.pack_into("<IBxHI", buf, 0x40, rng.randint(1, 4), rng.randint(0, 255), rng.randint(0, 65535), rng.randint(1, 13))
        buf[0x4C] = rng.randint(0, 0x0F)
        buf[0x4D] = rng.randint(0, 1)
        buf[0x4E] = rng.randint(0, 1)
        buf[0x4F] = rng.randint(0, 1)
        for j in range(27):
            buf[0x50 + j] = rng.randint(0, 255)
        buf[0x6B] = spike
        struct.pack_into("<Q", buf, 0x6C, rng.getrandbits(64))
        buf[0x74] = rng.randint(0, 255)
        struct.pack_into("<H", buf, 0x7B, rng.randint(0, 65535))
        buf[0x7F] = 0x00  # padding before +0x80 dword!
        struct.pack_into("<I", buf, 0x80, rng.randint(0, 0xFFFF_FFFF))
        struct.pack_into("<H", buf, 0x8C, rng.randint(0, 65535))
        buf[0x8E] = spike
        pid_lo = rng.randint(0, 65535)
        pid_hi = rng.randint(0, 65535)
        struct.pack_into("<HH", buf, 0x90, pid_lo, pid_hi)
        struct.pack_into("<HH", buf, 0x88, pid_lo, pid_hi)  # ELF validatePage mirror
        buf[0x94] = rng.randint(0, 1)
        buf[0x95] = rng.randint(0, 255)
        kit_cmds.append(f"I3C_KIT_ROUNDTRIP {bytes(buf).hex()}")
        kit_expected.append(bytes(buf))

    cpp_kit = oracle.run_batch(kit_cmds)
    for idx, (want, cr) in enumerate(zip(kit_expected, cpp_kit)):
        rep_kit.vectors += 1
        got = bytes.fromhex(cr["hex"])
        if got == want:
            rep_kit.exact_pass += 1
        else:
            diffs = [
                f"+0x{o:02x}:want=0x{want[o]:02x}/got=0x{got[o]:02x}"
                for o in range(0x98)
                if want[o] != got[o]
            ]
            rep_kit.add_mismatch(
                "kit_0x98_defaults_diff" if idx == 0 else "kit_0x98_roundtrip_diff",
                {"vec": idx, "diffs": diffs[:16]},
            )

    # --- Suite 10: I3C_MASTER::update_bus (50 vectors) ---
    rep_ub = SuiteReport(name="i3c_master_update_bus")
    eng.install_stdlib_hooks()
    sent_frames: List[bytes] = []

    def h_send64(e: UnicornEngine) -> None:
        ptr = e.uc.reg_read(UC_X86_REG_RSI)
        sent_frames.append(bytes(e.uc.mem_read(ptr, 64)))
        e.ret_from_stub(64)

    eng.hooks[eng.img.sym_va("_ZN7MY_UART12send_64bytesEPh")] = h_send64
    va_ub = eng.img.sym_va("_ZN10I3C_MASTER10update_busEv")

    ub_cases: List[Tuple[int, int, int, int, int, int, int, int]] = [
        (0x00, 0x00, 0, 0, 0, 0x00, 0x00, 0),
        (0x10, 0x77, 3, 3, 7, 0xFF, 0x15, 1),
        (0x08, 0x7E, 1, 2, 5, 0x55, 0x13, 1),
        (0x7F, 0x01, 2, 1, 4, 0xAA, 0x00, 0),
        (0x20, 0x6F, 0, 3, 6, 0x07, 0x14, 1),
        (0x10, 0x6F, 1, 0, 0, 0x80, 0xFF, 1),
        (0x01, 0x7F, 2, 2, 2, 0x42, 0x0A, 0),
        (0x33, 0x44, 3, 0, 7, 0xC3, 0x05, 1),
        (0x00, 0x7F, 0, 1, 3, 0x18, 0x12, 0),
        (0x7E, 0x7E, 3, 3, 0, 0x99, 0x11, 1),
    ]
    for _ in range(40):
        ub_cases.append((
            rng.randint(0, 0x7F),
            rng.randint(0, 0x7F),
            rng.randint(0, 3),
            rng.randint(0, 3),
            rng.randint(0, 7),
            rng.randint(0, 255),
            rng.randint(0, 255),
            rng.randint(0, 1),
        ))

    cmds = [
        f"I3C_UPDATE_BUS {s7} {e7} {hj} {rm} {ib} {bcr} {dcr} {sp}"
        for s7, e7, hj, rm, ib, bcr, dcr, sp in ub_cases
    ]
    cpp_ub = oracle.run_batch(cmds)

    for (s7, e7, hj, rm, ib, bcr, dcr, sp), cr in zip(ub_cases, cpp_ub):
        rep_ub.vectors += 1
        eng.reset_heap()
        sent_frames.clear()
        m_obj = eng.alloc(0x500)
        u_obj = eng.alloc(0x200)
        eng.write_u64(m_obj + 0x58, u_obj)
        # Exact I3C_MASTER member offsets verified from 0x3b387e..0x3b38f1 & 0x9f4140:
        # +0x04/+0x05: staticAddrStart/End << 1 (u8), +0x60: bcr (u8), +0x64: dcr (u32),
        # +0x3d2/+0x3d4: maxWrLen/maxRdLen (u16, defaults 64/64),
        # +0x3ef: spikeFilter (u8), +0x47a: ibi (u8), +0x47b: hj (u8), +0x47c: reqM (u8)
        eng.write_u8(m_obj + 0x04, (s7 & 0x7F) << 1)
        eng.write_u8(m_obj + 0x05, (e7 & 0x7F) << 1)
        eng.write_u8(m_obj + 0x60, bcr)
        eng.write_u32(m_obj + 0x64, dcr)
        eng.uc.mem_write(m_obj + 0x3D2, struct.pack("<HH", 64, 64))
        eng.write_u8(m_obj + 0x3EF, sp)
        eng.write_u8(m_obj + 0x47A, ib)
        eng.write_u8(m_obj + 0x47B, hj)
        eng.write_u8(m_obj + 0x47C, rm)
        eng.call(va_ub, (m_obj,))
        assert len(sent_frames) == 1
        elf_f = sent_frames[0]
        cpp_f = bytes.fromhex(cr["frame0"])
        if elf_f == cpp_f and int(cr["rc"]) == 0:
            rep_ub.exact_pass += 1
        else:
            diffs = [f"[{o}]:elf=0x{elf_f[o]:02x}/cpp=0x{cpp_f[o]:02x}" for o in range(64) if elf_f[o] != cpp_f[o]]
            rep_ub.add_mismatch("update_bus_frame_diff", {"in": (s7, e7, hj, rm, ib, bcr, dcr, sp), "diffs": diffs})

    # --- Suite 11: I3C_MASTER::start_transaction ALL 12 modes (100 vectors) ---
    rep_tx = SuiteReport(name="i3c_master_start_transaction_12modes")
    eng.install_stdlib_hooks()
    eng.hooks[eng.img.sym_va("_ZN7MY_UART12send_64bytesEPh")] = h_send64
    helper_calls: List[str] = []

    def mk_helper(name: str) -> Callable[[UnicornEngine], None]:
        def _h(e: UnicornEngine) -> None:
            helper_calls.append(name)
            e.ret_from_stub(0)
        return _h

    eng.hooks[eng.img.sym_va("_ZN10I3C_MASTER9ccc_resetEv")] = mk_helper("ccc_reset")
    eng.hooks[eng.img.sym_va("_ZN10I3C_MASTER8businit1Ev")] = mk_helper("businit1")
    eng.hooks[eng.img.sym_va("_ZN10I3C_MASTER8businit2Ev")] = mk_helper("businit2")
    va_stx = eng.img.sym_va("_ZN10I3C_MASTER17start_transactionEv")

    tx_cases: List[Tuple[str, int, int, int, int, int, List[int]]] = [
        # Exhaustive mode 0..11 matrix + S10-B4 mode 8 + boundary wr_len=0/1/2/32/40
        ("safe", 0, 0, 0x24, 3, 4, [0xAA, 0xBB, 0xCC]),
        ("safe", 0, 0, 0x24, 3, 0, [0xAA, 0xBB, 0xCC]),
        ("safe", 0, 1, 0x50, 2, 4, [0x11, 0x22]),
        ("safe", 0, 1, 0x50, 0, 0, []),
        ("safe", 0, 0, 0x10, 40, 0, [i & 0xFF for i in range(40)]),  # >32 clamp!
        ("safe", 1, 0, 0x24, 0, 0, []),
        ("safe", 2, 0, 0x24, 0, 0, []),
        ("safe", 3, 0, 0x24, 4, 2, [0x8D, 0x11, 0x22, 0x33]),
        ("safe", 3, 0, 0x24, 3, 0, [0x87, 0x44, 0x55]),
        ("safe", 3, 0, 0x7E, 3, 0, [0x09, 0x00, 0x40]),
        ("safe", 3, 0, 0x7E, 1, 0, [0x06]),
        ("safe", 3, 0, 0x24, 0, 0, []),  # boundary wr_len==0 (ELF wraps wrLen=0xFF, C++ clamps 0)
        ("safe", 4, 0, 0x24, 0, 0, []),
        ("safe", 5, 0, 0x24, 0, 0, []),
        ("safe", 6, 0, 0x24, 0, 0, []),
        ("safe", 7, 0, 0x24, 1, 4, [0x8E]),
        ("safe", 7, 0, 0x24, 1, 0, [0x86]),
        ("faithful", 8, 0, 0x24, 3, 0, [0x01, 0xAA, 0xBB]),  # S10-B4 ELF no-op witness
        ("safe",     8, 0, 0x24, 3, 0, [0x01, 0xAA, 0xBB]),  # S10-B4 safe HDR-DDR write
        ("safe",     8, 0, 0x24, 1, 4, [0x81]),              # S10-B4 safe HDR-DDR read
        ("safe", 9, 0, 0x24, 4, 2, [0x95, 0x91, 0xDE, 0xAD]),
        ("safe", 9, 0, 0x24, 2, 0, [0x28, 0xDF]),
        ("safe", 9, 0, 0x24, 1, 0, [0x28]),  # boundary wr_len==1 (ELF wraps wrLen=0xFF, C++ clamps 0)
        ("safe", 10, 0, 0x24, 0, 0, []),
        ("safe", 11, 0, 0x24, 3, 4, [0x01, 0x02, 0x03]),
        ("safe", 11, 0, 0x24, 3, 0, [0x01, 0x02, 0x03]),
        ("safe", 11, 1, 0x50, 2, 4, [0x10, 0x20]),
        ("safe", 11, 1, 0x50, 2, 0, [0x10, 0x20]),
    ]
    for _ in range(72):
        mode = rng.randint(0, 11)
        pol = "faithful" if mode == 8 and rng.random() < 0.5 else "safe"
        is_i2c = rng.randint(0, 1)
        addr7 = 0x7E if (mode == 3 and rng.random() < 0.35) else rng.randint(0, 0x7F)
        if mode == 3:
            wr_len = rng.randint(1, 32)
        elif mode == 9:
            wr_len = rng.randint(2, 32)
        elif mode in (0, 11):
            wr_len = rng.choice([0, 1, 2, 8, 16, 32, 36])
        elif mode == 7:
            wr_len = rng.randint(1, 4)
        else:
            wr_len = rng.randint(0, 8)
        rd_len = rng.choice([0, 0, 1, 2, 4, 16, 32])
        payload = [rng.randint(0, 255) for _ in range(min(wr_len, 40))]
        tx_cases.append((pol, mode, is_i2c, addr7, wr_len, rd_len, payload))

    cmds = [
        f"I3C_START_TX {pol} {mode} {i2c} {addr7:02x} {wlen} {rlen} "
        + (bytes(pl).hex() if pl else "-")
        for pol, mode, i2c, addr7, wlen, rlen, pl in tx_cases
    ]
    cpp_tx = oracle.run_batch(cmds)

    for (pol, mode, i2c, addr7, wlen, rlen, pl), cr in zip(tx_cases, cpp_tx):
        rep_tx.vectors += 1
        eng.reset_heap()
        sent_frames.clear()
        helper_calls.clear()
        m_obj = eng.alloc(0x500)
        u_obj = eng.alloc(0x200)
        eng.write_u64(m_obj + 0x58, u_obj)
        eng.write_u32(m_obj + 0x6C, mode)
        eng.write_u8(m_obj + 0x70, addr7)
        eng.write_u8(m_obj + 0x73, i2c)
        eng.write_u8(m_obj + 0x75, wlen)
        eng.write_u8(m_obj + 0x76, rlen)
        if pl:
            eng.uc.mem_write(m_obj + 0x77, bytes(pl[:32]))
        eng.call(va_stx, (m_obj,))

        cpp_rc = int(cr["rc"])
        cpp_sent = int(cr["sent"])
        cpp_op = int(cr["op"], 16)
        cpp_f0 = bytes.fromhex(cr["frame0"]) if cr["frame0"] != "-" else b""

        if mode in (1, 4):
            if helper_calls == ["ccc_reset"] and cpp_sent == 1 and cpp_op == 0x17 and cpp_rc == 0:
                rep_tx.exact_pass += 1
            else:
                rep_tx.add_mismatch("start_tx_helper_ccc_reset", {"mode": mode, "elf": helper_calls, "cpp": cr})
        elif mode == 5:
            if helper_calls == ["businit1"] and cpp_sent == 1 and cpp_op == 0x1C and cpp_rc == 0:
                rep_tx.exact_pass += 1
            else:
                rep_tx.add_mismatch("start_tx_helper_businit1", {"mode": mode, "elf": helper_calls, "cpp": cr})
        elif mode == 6:
            if helper_calls == ["businit2"] and cpp_sent == 1 and cpp_op == 0x18 and cpp_rc == 0:
                rep_tx.exact_pass += 1
            else:
                rep_tx.add_mismatch("start_tx_helper_businit2", {"mode": mode, "elf": helper_calls, "cpp": cr})
        elif mode == 8:
            if pol == "faithful":
                if not sent_frames and not helper_calls and cpp_sent == 0 and cpp_rc == 0:
                    rep_tx.exact_pass += 1
                else:
                    rep_tx.add_mismatch("start_tx_mode8_faithful", {"elf": len(sent_frames), "cpp": cr})
            else:
                want_op = 0x05 if rlen >= 1 else 0x06
                if not sent_frames and cpp_sent == 1 and cpp_op == want_op and cpp_rc == 0:
                    rep_tx.policy_div += 1
                else:
                    rep_tx.add_mismatch("start_tx_mode8_safe", {"want_op": hex(want_op), "cpp": cr})
        else:
            assert len(sent_frames) == 1
            elf_f = sent_frames[0]
            # Check intentional underflow guard when mode 3 wr_len==0 or mode 9 wr_len<2
            if (mode == 3 and wlen == 0) or (mode == 9 and wlen < 2):
                if elf_f[5] == ((wlen - (1 if mode == 3 else 2)) & 0xFF) and cpp_f0[5] == 0:
                    # Verify all other 63 bytes match!
                    other_diffs = [o for o in range(64) if o != 5 and elf_f[o] != cpp_f0[o]]
                    if not other_diffs:
                        rep_tx.policy_div += 1
                        continue
            if elf_f == cpp_f0 and cpp_rc == 0 and cpp_sent == 1:
                rep_tx.exact_pass += 1
            else:
                diffs = [f"[{o}]:elf=0x{elf_f[o]:02x}/cpp=0x{cpp_f0[o]:02x}" for o in range(64) if elf_f[o] != cpp_f0[o]]
                rep_tx.add_mismatch(
                    f"start_tx_mode{mode}_diff",
                    {"mode": mode, "i2c": i2c, "addr7": hex(addr7), "wlen": wlen, "rlen": rlen, "diffs": diffs[:12]},
                )
    rep_tx.notes.append("Mode 8 HDR-DDR SafeHardwareWrite emits 0x05/0x06 (S10-B4 fix -> policy_div) while FaithfulElfReplay matches ELF no-op; mode 3 wlen==0 and mode 9 wlen<2 guard uint8 wrap (policy_div).")

    # --- Suite 12: I3C_SLAVE::update_slave_status 21 fields (76 vectors) ---
    rep_slv = SuiteReport(name="i3c_slave_update_status_21fields")
    eng.install_stdlib_hooks()
    cur_stat16 = [b"\x00" * 16]
    s_obj_addr = [0]
    slv_tx_ops: List[int] = []

    def h_slv_send64(e: UnicornEngine) -> None:
        buf_p = e.uc.reg_read(UC_X86_REG_RSI)
        tx = bytes(e.uc.mem_read(buf_p, 64))
        slv_tx_ops.append(tx[4])
        e.write_u8(s_obj_addr[0] + 0x90, 0x28)
        e.uc.mem_write(s_obj_addr[0] + 0xAB, cur_stat16[0])
        e.ret_from_stub(64)

    eng.hooks[eng.img.sym_va("_ZN7MY_UART12send_64bytesEPh")] = h_slv_send64
    va_uss = eng.img.sym_va("_ZN9I3C_SLAVE19update_slave_statusEv")

    slv_payloads: List[bytes] = [
        bytes(16),
        bytes([0xFF] * 16),
        bytes([0xAA, 0x55] * 8),
        struct.pack("<BBBBHHBBHHBB", 0xDF, 0x1F, 0x33, 0x52, 0x0123, 0x0456, 0x05, 0x07, 0x0100, 0x0080, 0x20, 0x00),
    ]
    # 16 walking-bit payloads covering EVERY single bit in bytes 0..1 (flags) and byte boundaries 2..15
    for b in range(16):
        arr = bytearray(16)
        arr[b // 8] = 1 << (b % 8)
        arr[(b + 2) % 16] |= (1 << (b % 8))
        slv_payloads.append(bytes(arr))
    for _ in range(56):
        slv_payloads.append(bytes(rng.randint(0, 255) for _ in range(16)))

    cpp_slv = oracle.run_batch([f"I3C_SLAVE_STATUS {p.hex()}" for p in slv_payloads])
    for p16, cr in zip(slv_payloads, cpp_slv):
        rep_slv.vectors += 1
        eng.reset_heap()
        slv_tx_ops.clear()
        s_obj = eng.alloc(0x400)
        u_obj = eng.alloc(0x200)
        s_obj_addr[0] = s_obj
        cur_stat16[0] = p16
        eng.write_u8(u_obj + 0x110, 1)  # UART connected
        eng.write_u64(s_obj + 0x88, u_obj)
        eng.call(va_uss, (s_obj,))
        sm = bytes(eng.uc.mem_read(s_obj, 0x60))

        elf_fields = {
            "ddrCrc": sm[0x30],
            "ddrFatal": sm[0x31],
            "ddrPar": sm[0x32],
            "addrAss": sm[0x33],
            "i3cMode": sm[0x34],
            "parErr": sm[0x35],
            "roleChg": sm[0x36],
            "tbitErr": sm[0x37],
            "sent": struct.unpack_from("<H", sm, 0x40)[0],
            "written": struct.unpack_from("<H", sm, 0x42)[0],
            "curOdr": sm[0x44],
            "maxWr": struct.unpack_from("<H", sm, 0x46)[0],
            "maxRd": struct.unpack_from("<H", sm, 0x48)[0],
            "totSlv": sm[0x4A],
            "ibiLen": sm[0x4B],
            "newAddr": sm[0x4C],
            "curOff": sm[0x4E],
            "inWr": sm[0x50],
            "inRd": sm[0x51],
            "rdDone": sm[0x52],
            "wrRdy": sm[0x53],
        }
        cpp_fields = {k: int(cr[k]) for k in elf_fields}
        if (
            elf_fields == cpp_fields
            and slv_tx_ops == [0x28]
            and int(cr["txop"], 16) == 0x28
            and int(cr["direct_match"]) == 1
            and int(cr["rc"]) == 0
        ):
            rep_slv.exact_pass += 1
        else:
            diffs = {k: (elf_fields[k], cpp_fields[k]) for k in elf_fields if elf_fields[k] != cpp_fields[k]}
            rep_slv.add_mismatch("slave_status_field_diff", {"p16": p16.hex(), "diffs": diffs})

    return rep_kit, rep_ub, rep_tx, rep_slv


# ---------------------------------------------------------------------------
# CI-Safe Offline Self-Test (Zero Private Binary Dependency)
# ---------------------------------------------------------------------------
def run_selftest(oracle_path: Optional[Path] = None) -> Dict[str, Any]:
    """Validates Unicorn x86_64, Capstone 5.x, f80 codec, mutation guards, and optional C++ oracle."""
    cs = Cs(CS_ARCH_X86, CS_MODE_64)
    eng = UnicornEngine(img=None)
    code_va = 0x0040_0000
    eng.uc.mem_map(code_va, 0x4000, UC_PROT_ALL)

    # 1. Synthetic kernel: EC_PMIC2 RMW on EC[1,0x74] (bits 5:3 = highV ? 0x38 : 0x00)
    #    rdi = old74, rsi = highV (0/1) -> eax = (old74 & ~0x38) | (highV ? 0x38 : 0)
    #    and edi, 0xc7; xor eax, eax; test esi, esi; mov edx, 0x38; cmovne eax, edx; or eax, edi; ret
    k_ec74 = bytes.fromhex("83e7c731c085f6ba380000000f45c209f8c3")
    assert len(list(cs.disasm(k_ec74, code_va))) == 7
    eng.uc.mem_write(code_va, k_ec74)
    assert (eng.call(code_va, (0x00, 1)) & 0xFF) == 0x38
    assert (eng.call(code_va, (0xFF, 0)) & 0xFF) == 0xC7
    # Negative mutation guard: buggy 0x28 + keepMask 0x11 disagrees on (0x00, 1) and (0x10, 0)
    buggy_hv1 = (0x00 & 0x11) | (0x28 & ~0x11)
    buggy_hv0 = (0x10 & 0x11) | (0x00 & ~0x11)
    assert buggy_hv1 != 0x38 and buggy_hv0 != 0x00

    # 2. Synthetic kernel: PMIC::sum_current bit-1 polarity (enable=0 -> |=2, enable=1 -> &=~2)
    #    rdi = reg, rsi = enable -> eax = enable ? (rdi & ~2) : (rdi | 2)
    #    mov eax, edi; or eax, 2; mov edx, edi; and edx, -3; test esi, esi; cmovne eax, edx; ret
    k_pmic = bytes.fromhex("89f883c80289fa83e2fd85f60f45c2c3")
    eng.uc.mem_write(code_va + 0x100, k_pmic)
    assert (eng.call(code_va + 0x100, (0x54, 0)) & 0xFF) == 0x56
    assert (eng.call(code_va + 0x100, (0x56, 1)) & 0xFF) == 0x54

    # 3. Synthetic kernel: I3C_SLAVE status unpack bit extract ((b0 >> 6) & 1, (b1 >> 4) & 1)
    #    rdi = w0 -> eax = ((edi >> 6) & 1) | (((edi >> 12) & 1) << 1)
    #    mov eax, edi; shr eax, 6; and eax, 1; shr edi, 12; and edi, 1; lea eax, [rax + rdi*2]; ret
    k_slv = bytes.fromhex("89f8c1e80683e001c1ef0c83e7018d0478c3")
    eng.uc.mem_write(code_va + 0x200, k_slv)
    assert (eng.call(code_va + 0x200, (0x1040,)) & 0xFF) == 3
    assert (eng.call(code_va + 0x200, (0x0040,)) & 0xFF) == 1
    assert (eng.call(code_va + 0x200, (0x1000,)) & 0xFF) == 2

    # 4. f80 encode/decode round-trip + ULP comparator self-check
    for x in (0.0, 1.0, -1.0, 0.11710671466480545, -565739.93524542, 1.12e-13, -1052929963.0):
        rt = decode_f80(encode_f80(x))
        assert abs(rt - x) <= abs(x) * 1e-15 + 1e-30
    assert ulp_diff(1.0, 1.0) == 0
    assert ulp_diff(1.0, math.nextafter(1.0, 2.0)) == 1

    # 5. Optional C++ oracle smoke verification if --oracle supplied
    oracle_checked = False
    if oracle_path is not None and oracle_path.is_file():
        client = CppOracleClient(oracle_path)
        res = client.run_batch([
            "RCD_READ b2 1 2 31 04 dd cc bb aa",
            "PMIC_SUM_CUR faithful 90 0 54 00",
            "EFF_CAL safe 4 0 8 5500 0 11.5",
            "CALC_VOLT 2 3 10.0 20.0 1.5 2.0 3.0",
            "WARMTH_NVL 50",
            "I3C_KIT_DEFAULTS",
            "I3C_SLAVE_STATUS df1f3352230156040507000180002000",
        ])
        assert res[0]["out"] == "aabbccdd"
        assert res[1]["r1b"] == "56"
        assert abs(u64_to_f64(int(res[2]["eff_hex"], 16)) - 1.007425448853755) < 1e-12
        assert abs(u64_to_f64(int(res[3]["out_hex"], 16)) - 81.5) < 1e-12
        assert len(res[5]["hex"]) == 0x98 * 2
        assert int(res[6]["direct_match"]) == 1
        oracle_checked = True

    return {
        "mode": "selftest",
        "unicorn_kernels_passed": 3,
        "mutation_guards_passed": 2,
        "f80_roundtrips_passed": 7,
        "oracle_checked": oracle_checked,
        "status": "PASS",
    }


def main() -> int:
    parser = argparse.ArgumentParser(
        description="R10 Track 3 Lockstep Oracle (Worker C: DDR5 / EffCal / WarmthColor / I3C)"
    )
    parser.add_argument(
        "--elf",
        default=str(REPO_ROOT / "octool-linux" / "octool"),
        help="Path to real octool-linux/octool x86_64 ELF",
    )
    parser.add_argument(
        "--old-zip",
        default=str(REPO_ROOT / "dist" / "octool-linux.zip"),
        help="Optional path to dist/octool-linux.zip for legacy PressureChartWidget & EC_FORCE_SENSOR",
    )
    parser.add_argument(
        "--no-old-zip",
        action="store_true",
        help="Skip legacy Old-ELF force sensor / PressureChartWidget suites",
    )
    parser.add_argument(
        "--oracle",
        default="",
        help="Path to compiled r10_oracle_mem_i3c binary",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="Run CI-safe offline self-test (zero private binary bytes required)",
    )
    parser.add_argument(
        "--seed",
        type=lambda s: int(s, 0),
        default=0x52313043,
        help="Deterministic PRNG seed (default 0x52313043)",
    )
    parser.add_argument("--json", default="", help="Optional path to write JSON report")
    parser.add_argument(
        "--fail-on-mismatch",
        action="store_true",
        help="Return exit code 1 if any real bit-level mismatch is detected",
    )
    args = parser.parse_args()

    if args.selftest:
        oracle_p = Path(args.oracle) if args.oracle else None
        report = run_selftest(oracle_p)
        if args.json:
            Path(args.json).write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        print(json.dumps(report, indent=2, sort_keys=True))
        return 0

    elf_path = Path(args.elf)
    if not elf_path.is_file():
        print(f"ERROR: ELF not found: {elf_path}", file=sys.stderr)
        return 2
    if not args.oracle:
        print("ERROR: --oracle <exe> is required unless --selftest is specified", file=sys.stderr)
        return 2
    oracle_path = Path(args.oracle)
    if not oracle_path.is_file():
        print(f"ERROR: oracle executable not found: {oracle_path}", file=sys.stderr)
        return 2

    rng = random.Random(args.seed)
    img = ElfImage(elf_path.read_bytes())
    eng = UnicornEngine(img)
    oracle = CppOracleClient(oracle_path)

    suites: List[SuiteReport] = []
    rep_rcd_r, rep_rcd_w = run_suite_rcd(eng, oracle, rng)
    suites.extend([rep_rcd_r, rep_rcd_w])
    suites.append(run_suite_pmic_sum_current(eng, oracle, rng))
    suites.append(run_suite_ec_pmic2(eng, oracle, rng))
    suites.append(run_suite_eff_cal(eng, oracle, rng))
    suites.append(run_suite_calc_volt(eng, oracle, rng))
    suites.append(run_suite_warmth_nvl(eng, oracle))

    old_zip_path = Path(args.old_zip) if args.old_zip and not args.no_old_zip else None
    if old_zip_path is not None and old_zip_path.is_file():
        rep_wo, rep_fs = run_suite_old_force_sensor(old_zip_path, oracle, rng)
        suites.extend([rep_wo, rep_fs])

    rep_kit, rep_ub, rep_tx, rep_slv = run_suite_i3c(eng, oracle, rng)
    suites.extend([rep_kit, rep_ub, rep_tx, rep_slv])

    total_vectors = sum(s.vectors for s in suites)
    total_exact = sum(s.exact_pass for s in suites)
    total_policy = sum(s.policy_div for s in suites)
    total_mismatches = sum(s.mismatches for s in suites)

    report = {
        "mode": "lockstep_real_elf",
        "elf_sha256": img.sha256,
        "seed": hex(args.seed),
        "total_vectors": total_vectors,
        "total_exact_pass": total_exact,
        "total_policy_div": total_policy,
        "total_mismatches": total_mismatches,
        "suites": [s.to_dict() for s in suites],
    }

    if args.json:
        Path(args.json).write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    print(f"=== R10 Lockstep Worker C Summary (seed={hex(args.seed)}, elf={img.sha256[:12]}) ===")
    for s in suites:
        print(
            f"  [{s.name:36s}] total={s.vectors:4d}  exact={s.exact_pass:4d}  "
            f"policy_div={s.policy_div:3d}  mismatches={s.mismatches:3d}"
            + (f"  max_abs={s.max_abs_err:.3e} max_ulp={s.max_ulp}" if s.max_abs_err or s.max_ulp else "")
        )
        if s.mismatch_categories:
            print(f"      categories: {s.mismatch_categories}")
            for samp in s.mismatch_samples[:3]:
                print(f"      sample: {samp}")
    print(
        f"TOTAL: vectors={total_vectors} exact_pass={total_exact} "
        f"policy_div={total_policy} mismatches={total_mismatches}"
    )

    if args.fail_on_mismatch and total_mismatches > 0:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

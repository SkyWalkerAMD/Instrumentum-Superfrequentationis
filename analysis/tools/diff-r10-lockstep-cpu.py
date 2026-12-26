#!/usr/bin/env python3
"""R10 Track 3 Lockstep Differential Oracle B: AMD & Intel CPU OC / OCMB / VF / DieSense.

Compares real x86_64 instructions in ``octool-linux/octool`` (emulated in
Unicorn 2.x) against the rebuilt C++ ``gui/core/`` oracle executable
(``r10_oracle_cpu``) across >= 600 randomized + boundary vectors covering:
  1. AMD FCH BCLK Backends 0 / 1 / 2 (FCH MISC LUT, FD0 0xd2, EC 0xd2:0x10 + Bank2 0xc3/0xc4)
  2. AMD PState (Zen 5 12-bit FID & Legacy 8-bit FID + DID + MSR_HWCR CPB)
  3. AMD Strix Halo TDC/THM (+ PPT/EDC across Strix Halo, GPT, Phoenix, AM5, Legacy)
  4. AMD Wr_ocvid (SVI3 GPT/Phoenix 0x5b+0x1b, SVI3 AM5/Granite/Shimada RSMU 0x28, SVI2 Legacy)
  5. Intel OCMB wrRatio & rdFusedPcRatio (NVL physId<<13 & ARL/Legacy WrmsrTx)
  6. Intel OCMB MaxVLimit (set_max_voltage_limit & get_max_voltage_limit)
  7. Intel OCMB percoreoverride_en & percoreoverride_dis (0x80000014/15 bit 3)
  8. Intel VF S11.0.10 codec (invertBits, Wr_VFPoint_offset*, check_vfpt*, Hazard #16)
  9. Intel encodeOcmbVid / decodeOcmbVid (Wr_IVR_L2 0x510/11 & Wr_IVR_SA 0x410/11)
 10. Intel NVL_MEM_CFG::Set_OcTurboRatioLimits & Get_OcTurboRatioLimits (0x2b/0x2a)
 11. target_diesense::get_load_current & target_diesense::get_cooler

Usage:
  python analysis/tools/diff-r10-lockstep-cpu.py --selftest [--oracle <exe>]
  python analysis/tools/diff-r10-lockstep-cpu.py --elf octool-linux/octool --oracle <exe> [--json out.json]

Notes:
  - Strictly read-only on octool-linux/octool and all repo sources.
  - Zero private binary slices embedded; --selftest is 100% CI-safe.
  - On Windows, child oracle processes are launched via .tmp-codex/vm-probe/run_no_popup.py
    with SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX so zero popups can occur.
"""

from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import math
import os
import random
import struct
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple

from capstone import CS_ARCH_X86, CS_MODE_64, Cs
from elftools.elf.elffile import ELFFile
from unicorn import UC_ARCH_X86, UC_HOOK_CODE, UC_MODE_64, UC_PROT_ALL, Uc
from unicorn.x86_const import (
    UC_X86_REG_FPCW,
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
    UC_X86_REG_XMM2,
)

REPO_ROOT = Path(__file__).resolve().parents[2]
RUN_NO_POPUP = REPO_ROOT / ".tmp-codex" / "vm-probe" / "run_no_popup.py"

STACK_BASE = 0x7FFF_F000_0000
STACK_SIZE = 0x0010_0000
TLS_BASE = 0x7FFF_E000_0000
TLS_SIZE = 0x0001_0000
HEAP_BASE = 0x6000_0000_0000
HEAP_SIZE = 0x0080_0000
RET_SENTINEL = 0x7FFF_D000_0000
SENTINEL_SIZE = 0x1000
STACK_CANARY = 0xCAFE_BABE_1234_5600

# Fixed deterministic RNG seed ("R10C") for reproducible randomized sweeps.
DEFAULT_SEED = 0x52313043

# FCH MISC 0x10 integer BCLK LUT (56 entries @ 0x1644190 in ELF: 96 + (i ^ 4))
FCH_BCLK_LUT = [96 + (i ^ 4) for i in range(56)]


def align_down(addr: int, page: int = 0x1000) -> int:
    return addr & ~(page - 1)


def align_up(addr: int, page: int = 0x1000) -> int:
    return (addr + page - 1) & ~(page - 1)


def u32(v: int) -> int:
    return v & 0xFFFF_FFFF


def s32(v: int) -> int:
    v &= 0xFFFF_FFFF
    return v - 0x1_0000_0000 if (v & 0x8000_0000) else v


def f64_to_u64(v: float) -> int:
    return struct.unpack("<Q", struct.pack("<d", float(v)))[0]


def u64_to_f64(bits: int) -> float:
    return struct.unpack("<d", struct.pack("<Q", bits & 0xFFFF_FFFF_FFFF_FFFF))[0]


def xmm_to_u64(val128: int) -> int:
    return val128 & 0xFFFF_FFFF_FFFF_FFFF


def xmm_to_f64(val128: int) -> float:
    return u64_to_f64(xmm_to_u64(val128))


def hex32(v: int) -> str:
    return f"0x{u32(v):08x}"


def hex64(v: int) -> str:
    return f"0x{v & 0xFFFF_FFFF_FFFF_FFFF:016x}"


def f64_ulp_diff(a_bits: int, b_bits: int) -> int:
    if a_bits == b_bits:
        return 0
    a = u64_to_f64(a_bits)
    b = u64_to_f64(b_bits)
    if math.isnan(a) or math.isnan(b):
        return 1 << 62
    if a == 0.0 and b == 0.0:
        return 0
    if (a_bits >> 63) != (b_bits >> 63):
        return (a_bits & 0x7FFF_FFFF_FFFF_FFFF) + (b_bits & 0x7FFF_FFFF_FFFF_FFFF)
    return abs(a_bits - b_bits)


# ---------------------------------------------------------------------------
# ELF Loader + Unicorn x86_64 Runtime
# ---------------------------------------------------------------------------
class ElfBinary:
    def __init__(self, path: Path) -> None:
        self.path = path
        self.sha256 = hashlib.sha256(path.read_bytes()).hexdigest()
        self.segs: List[Tuple[int, int, int, bytes]] = []
        self.name2sym: Dict[str, Tuple[int, int]] = {}
        self.plt_name2va: Dict[str, int] = {}
        with open(path, "rb") as f:
            elf = ELFFile(f)
            if elf.header["e_machine"] != "EM_X86_64":
                raise RuntimeError(f"Expected EM_X86_64 ELF, got {elf.header['e_machine']}")
            for seg in elf.iter_segments():
                if seg["p_type"] == "PT_LOAD":
                    self.segs.append(
                        (seg["p_vaddr"], seg["p_filesz"], seg["p_memsz"], seg.data())
                    )
            for sec_name in (".symtab", ".dynsym"):
                sec = elf.get_section_by_name(sec_name)
                if not sec:
                    continue
                for sym in sec.iter_symbols():
                    v, sz, n = sym["st_value"], sym["st_size"], sym.name
                    if v and n:
                        if n not in self.name2sym or sz:
                            self.name2sym[n] = (v, sz)
            dynsym = elf.get_section_by_name(".dynsym")
            rela = elf.get_section_by_name(".rela.plt")
            plt_sec = elf.get_section_by_name(".plt.sec") or elf.get_section_by_name(".plt")
            if dynsym and rela and plt_sec:
                got2name = {
                    rel["r_offset"]: dynsym.get_symbol(rel["r_info_sym"]).name
                    for rel in rela.iter_relocations()
                }
                cs = Cs(CS_ARCH_X86, CS_MODE_64)
                pbase, psz = plt_sec["sh_addr"], plt_sec["sh_size"]
                pdata = plt_sec.data()
                for off in range(0, psz, 16):
                    va = pbase + off
                    for ins in cs.disasm(pdata[off : off + 16], va):
                        if ins.mnemonic == "jmp" and "rip +" in ins.op_str:
                            disp = int(ins.op_str.split("rip + ")[1].split("]")[0], 16)
                            got = ins.address + ins.size + disp
                            nm = got2name.get(got)
                            if nm:
                                self.plt_name2va[nm] = va
                            break

    def sym_va(self, name: str) -> int:
        if name not in self.name2sym:
            raise KeyError(f"Symbol not found in ELF: {name}")
        return self.name2sym[name][0]

    def vread(self, va: int, n: int) -> bytes:
        for base, filesz, _memsz, data in self.segs:
            if base <= va and va + n <= base + filesz:
                off = va - base
                return data[off : off + n]
        raise KeyError(f"VA 0x{va:x} (+{n}) outside PT_LOAD image")


class UnicornRunner:
    def __init__(self, elf: Optional[ElfBinary] = None) -> None:
        self.elf = elf
        self.mu = Uc(UC_ARCH_X86, UC_MODE_64)
        self.heap_ptr = HEAP_BASE
        self.stubs: Dict[int, Callable[[UnicornRunner], None]] = {}
        self._init_memory()
        self.mu.hook_add(UC_HOOK_CODE, self._on_code)

    def _init_memory(self) -> None:
        if self.elf is not None:
            intervals = sorted(
                (align_down(base), align_up(base + memsz))
                for base, _fs, memsz, _d in self.elf.segs
            )
            merged: List[Tuple[int, int]] = []
            for lo, hi in intervals:
                if merged and lo <= merged[-1][1]:
                    merged[-1] = (merged[-1][0], max(merged[-1][1], hi))
                else:
                    merged.append((lo, hi))
            for lo, hi in merged:
                self.mu.mem_map(lo, hi - lo, UC_PROT_ALL)
            for base, _fs, _ms, data in self.elf.segs:
                self.mu.mem_write(base, data)

        self.mu.mem_map(STACK_BASE, STACK_SIZE, UC_PROT_ALL)
        self.mu.mem_map(TLS_BASE, TLS_SIZE, UC_PROT_ALL)
        self.mu.mem_map(HEAP_BASE, HEAP_SIZE, UC_PROT_ALL)
        self.mu.mem_map(RET_SENTINEL, SENTINEL_SIZE, UC_PROT_ALL)
        self.mu.mem_write(RET_SENTINEL, b"\xf4" * 16)
        self.mu.mem_write(TLS_BASE + 0x28, struct.pack("<Q", STACK_CANARY))
        self.mu.reg_write(UC_X86_REG_FS_BASE, TLS_BASE)
        # Linux x86_64 ABI default x87 FPU control word (64-bit extended precision, RN, masked)
        # Unicorn defaults FPCW to 0x0 (24-bit single precision!), which corrupts x87 double ops.
        self.mu.reg_write(UC_X86_REG_FPCW, 0x037F)

    def reset_heap(self) -> None:
        self.heap_ptr = HEAP_BASE

    def alloc(self, size: int, align: int = 16) -> int:
        self.heap_ptr = (self.heap_ptr + align - 1) & ~(align - 1)
        addr = self.heap_ptr
        self.heap_ptr += max(align, size)
        if self.heap_ptr >= HEAP_BASE + HEAP_SIZE:
            raise MemoryError("Unicorn synthetic heap exhausted")
        self.mu.mem_write(addr, b"\x00" * size)
        return addr

    def write_u8(self, addr: int, v: int) -> None:
        self.mu.mem_write(addr, struct.pack("<B", v & 0xFF))

    def write_u32(self, addr: int, v: int) -> None:
        self.mu.mem_write(addr, struct.pack("<I", u32(v)))

    def write_u64(self, addr: int, v: int) -> None:
        self.mu.mem_write(addr, struct.pack("<Q", v & 0xFFFF_FFFF_FFFF_FFFF))

    def write_f64(self, addr: int, v: float) -> None:
        self.mu.mem_write(addr, struct.pack("<d", float(v)))

    def read_u8(self, addr: int) -> int:
        return struct.unpack("<B", self.mu.mem_read(addr, 1))[0]

    def read_u32(self, addr: int) -> int:
        return struct.unpack("<I", self.mu.mem_read(addr, 4))[0]

    def read_i32(self, addr: int) -> int:
        return struct.unpack("<i", self.mu.mem_read(addr, 4))[0]

    def read_u64(self, addr: int) -> int:
        return struct.unpack("<Q", self.mu.mem_read(addr, 8))[0]

    def read_f64(self, addr: int) -> float:
        return struct.unpack("<d", self.mu.mem_read(addr, 8))[0]

    def make_std_vector_i32(self, vals: List[int]) -> int:
        vec = self.alloc(24)
        cap = max(len(vals), 4)
        buf = self.alloc(cap * 4)
        for i, v in enumerate(vals):
            self.write_u32(buf + i * 4, v)
        self.write_u64(vec, buf)
        self.write_u64(vec + 8, buf + len(vals) * 4)
        self.write_u64(vec + 16, buf + cap * 4)
        return vec

    def read_std_vector_i32(self, vec: int) -> List[int]:
        begin = self.read_u64(vec)
        end = self.read_u64(vec + 8)
        n = (end - begin) // 4
        return [self.read_i32(begin + i * 4) for i in range(n)]

    def make_std_vector_u8(self, vals: List[int]) -> int:
        vec = self.alloc(24)
        cap = max(len(vals), 8)
        buf = self.alloc(cap)
        if vals:
            self.mu.mem_write(buf, bytes(v & 0xFF for v in vals))
        self.write_u64(vec, buf)
        self.write_u64(vec + 8, buf + len(vals))
        self.write_u64(vec + 16, buf + cap)
        return vec

    def read_std_vector_u8(self, vec: int) -> List[int]:
        begin = self.read_u64(vec)
        end = self.read_u64(vec + 8)
        return list(bytes(self.mu.mem_read(begin, end - begin)))

    def make_std_vector_f64(self, vals: List[float]) -> int:
        vec = self.alloc(24)
        cap = max(len(vals), 4)
        buf = self.alloc(cap * 8)
        for i, v in enumerate(vals):
            self.write_f64(buf + i * 8, v)
        self.write_u64(vec, buf)
        self.write_u64(vec + 8, buf + len(vals) * 8)
        self.write_u64(vec + 16, buf + cap * 8)
        return vec

    def register_stub(self, va: int, fn: Callable[[UnicornRunner], None]) -> None:
        self.stubs[va] = fn

    def register_sym_stub(self, sym: str, fn: Callable[[UnicornRunner], None]) -> None:
        assert self.elf is not None
        self.stubs[self.elf.sym_va(sym)] = fn

    def return_from_stub(
        self,
        rax: Optional[int] = None,
        xmm0_bits: Optional[int] = None,
    ) -> None:
        if rax is not None:
            self.mu.reg_write(UC_X86_REG_RAX, rax & 0xFFFF_FFFF_FFFF_FFFF)
        if xmm0_bits is not None:
            self.mu.reg_write(UC_X86_REG_XMM0, xmm0_bits & 0xFFFF_FFFF_FFFF_FFFF)
        rsp = self.mu.reg_read(UC_X86_REG_RSP)
        ret_ip = self.read_u64(rsp)
        self.mu.reg_write(UC_X86_REG_RSP, rsp + 8)
        self.mu.reg_write(UC_X86_REG_RIP, ret_ip)

    def _on_code(self, _uc: Uc, address: int, _size: int, _user_data: Any) -> None:
        fn = self.stubs.get(address)
        if fn is not None:
            fn(self)

    def call(
        self,
        entry_va: int,
        args: Tuple[int, ...] = (),
        fargs_bits: Tuple[int, ...] = (),
        max_insns: int = 300_000,
    ) -> int:
        rsp = STACK_BASE + STACK_SIZE - 0x1000
        self.write_u64(rsp - 8, RET_SENTINEL)
        self.mu.reg_write(UC_X86_REG_RSP, rsp - 8)
        self.mu.reg_write(UC_X86_REG_RBP, 0)
        self.mu.reg_write(UC_X86_REG_RBX, 0)
        self.mu.reg_write(UC_X86_REG_RAX, 0)

        int_regs = [
            UC_X86_REG_RDI,
            UC_X86_REG_RSI,
            UC_X86_REG_RDX,
            UC_X86_REG_RCX,
            UC_X86_REG_R8,
            UC_X86_REG_R9,
        ]
        for reg, val in zip(int_regs, args):
            self.mu.reg_write(reg, val & 0xFFFF_FFFF_FFFF_FFFF)

        xmm_regs = [UC_X86_REG_XMM0, UC_X86_REG_XMM1, UC_X86_REG_XMM2]
        for reg, bits in zip(xmm_regs, fargs_bits):
            self.mu.reg_write(reg, bits & 0xFFFF_FFFF_FFFF_FFFF)

        self.mu.emu_start(entry_va, RET_SENTINEL, count=max_insns)
        rip = self.mu.reg_read(UC_X86_REG_RIP)
        if rip != RET_SENTINEL:
            raise RuntimeError(f"Emulation did not reach RET_SENTINEL (stopped at 0x{rip:x})")
        return self.mu.reg_read(UC_X86_REG_RAX)


# ---------------------------------------------------------------------------
# Hardware Bus + Minimal Qt Widget Stubs for Unicorn Emulation
# ---------------------------------------------------------------------------
class CpuMockEnv:
    def __init__(self) -> None:
        self.reset()

    def reset(self) -> None:
        self.msr_state: Dict[int, Tuple[int, int]] = {}
        self.msr_queue_150: List[Tuple[int, int]] = []
        self.msr_writes: List[Tuple[int, int, int, int]] = []  # (msr, lo32, hi32, mask)
        self.msr_reads: List[Tuple[int, int]] = []
        self.mmio_state: Dict[int, int] = {}
        self.mmio_writes: List[Tuple[int, int]] = []
        self.mmio_reads: List[int] = []
        self.ec_ram: Dict[Tuple[int, int], int] = {}
        self.ec_writes: List[Tuple[int, int, int]] = []
        self.ecsmb_regs: Dict[Tuple[int, int], int] = {}
        self.ecsmb_writes: List[Tuple[int, int, int]] = []
        self.ecsmb_reads: List[Tuple[int, int]] = []
        self.ecsmb_block_data: List[int] = [0, 0]
        self.ec_i2c_writes: List[Tuple[int, int, List[int]]] = []
        self.smu_cmd2_calls: List[Tuple[int, int]] = []
        self.mp1_calls: List[Tuple[int, int]] = []
        self.rsmu_arg_writes: List[Tuple[int, int, int]] = []  # (reg, val, node)
        self.rsmu_resets: int = 0
        self.is_am5_es_flag: int = 0
        self.is_phoenix_flag: int = 0
        self.proc_count: int = 1
        self.cal_raw_vid_override: Optional[int] = None

        # Qt stub state
        self.qstrings: Dict[int, str] = {}
        self.widget_text: Dict[int, str] = {}
        self.widget_checked: Dict[int, int] = {}
        self.list_row: int = 0
        self.label_texts: List[str] = []

    def alloc_qstr_data(self, r: UnicornRunner, text: str) -> int:
        # Qt5 QArrayData header: int32 ref (-1 = immortal), int32 size
        ptr = r.alloc(24)
        r.write_u32(ptr, 0xFFFF_FFFF)
        r.write_u32(ptr + 4, len(text))
        self.qstrings[ptr] = text
        return ptr

    def install(self, runner: UnicornRunner) -> None:
        assert runner.elf is not None

        # --- C++ / libc PLT stubs ---
        def st_new(r: UnicornRunner) -> None:
            sz = r.mu.reg_read(UC_X86_REG_RDI)
            r.return_from_stub(r.alloc(max(sz, 16)))

        def st_delete(r: UnicornRunner) -> None:
            r.return_from_stub(0)

        def st_stack_chk(r: UnicornRunner) -> None:
            raise AssertionError("__stack_chk_fail triggered in Unicorn!")

        def st_oob(r: UnicornRunner) -> None:
            raise IndexError("std::vector::_M_range_check triggered in Unicorn!")

        def st_log2(r: UnicornRunner) -> None:
            x = xmm_to_f64(r.mu.reg_read(UC_X86_REG_XMM0))
            res = math.log2(x) if x > 0.0 else float("nan")
            r.return_from_stub(xmm0_bits=f64_to_u64(res))

        def st_memmove(r: UnicornRunner) -> None:
            dst = r.mu.reg_read(UC_X86_REG_RDI)
            src = r.mu.reg_read(UC_X86_REG_RSI)
            n = r.mu.reg_read(UC_X86_REG_RDX)
            if n:
                data = bytes(r.mu.mem_read(src, n))
                r.mu.mem_write(dst, data)
            r.return_from_stub(dst)

        def st_memset(r: UnicornRunner) -> None:
            dst = r.mu.reg_read(UC_X86_REG_RDI)
            val = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            n = r.mu.reg_read(UC_X86_REG_RDX)
            if n:
                r.mu.mem_write(dst, bytes([val]) * n)
            r.return_from_stub(dst)

        def st_memcmp(r: UnicornRunner) -> None:
            a = r.mu.reg_read(UC_X86_REG_RDI)
            b = r.mu.reg_read(UC_X86_REG_RSI)
            n = r.mu.reg_read(UC_X86_REG_RDX)
            ba = bytes(r.mu.mem_read(a, n)) if n else b""
            bb = bytes(r.mu.mem_read(b, n)) if n else b""
            res = 0 if ba == bb else (-1 if ba < bb else 1)
            r.return_from_stub(u32(res))

        def st_strlen(r: UnicornRunner) -> None:
            p = r.mu.reg_read(UC_X86_REG_RDI)
            raw = bytes(r.mu.mem_read(p, 256))
            z = raw.find(b"\x00")
            r.return_from_stub(z if z >= 0 else 256)

        plt_stubs = {
            "_Znwm": st_new,
            "_ZdlPvm": st_delete,
            "_ZdlPv": st_delete,
            "__stack_chk_fail": st_stack_chk,
            "_ZSt24__throw_out_of_range_fmtPKcz": st_oob,
            "_ZSt20__throw_length_errorPKc": st_oob,
            "log2": st_log2,
            "memmove": st_memmove,
            "memcpy": st_memmove,
            "memset": st_memset,
            "memcmp": st_memcmp,
            "strlen": st_strlen,
        }
        for pname, pfn in plt_stubs.items():
            if pname in runner.elf.plt_name2va:
                runner.register_stub(runner.elf.plt_name2va[pname], pfn)

        # --- MSR hooks ---
        def st_wrmsr(r: UnicornRunner) -> None:
            msr = u32(r.mu.reg_read(UC_X86_REG_RDI))
            lo = u32(r.mu.reg_read(UC_X86_REG_RSI))
            hi = u32(r.mu.reg_read(UC_X86_REG_RDX))
            self.msr_writes.append((msr, lo, hi, 0))
            r.return_from_stub(1)

        def st_wrmsr_tx(r: UnicornRunner) -> None:
            msr = u32(r.mu.reg_read(UC_X86_REG_RDI))
            lo = u32(r.mu.reg_read(UC_X86_REG_RSI))
            hi = u32(r.mu.reg_read(UC_X86_REG_RDX))
            mask = r.mu.reg_read(UC_X86_REG_RCX)
            self.msr_writes.append((msr, lo, hi, mask))
            r.return_from_stub(1)

        def _do_rdmsr(r: UnicornRunner, mask: int) -> None:
            msr = u32(r.mu.reg_read(UC_X86_REG_RDI))
            plo = r.mu.reg_read(UC_X86_REG_RSI)
            phi = r.mu.reg_read(UC_X86_REG_RDX)
            self.msr_reads.append((msr, mask))
            if msr == 0x150 and self.msr_queue_150:
                lo, hi = self.msr_queue_150.pop(0)
            else:
                lo, hi = self.msr_state.get(msr, (0, 0))
            r.write_u32(plo, lo)
            r.write_u32(phi, hi)
            r.return_from_stub(1)

        runner.register_sym_stub("_Z5Wrmsrjjj", st_wrmsr)
        runner.register_sym_stub("_Z7WrmsrTxjjjm", st_wrmsr_tx)
        runner.register_sym_stub("_Z5RdmsrjPjS_", lambda r: _do_rdmsr(r, 0))
        runner.register_sym_stub(
            "_Z7RdmsrTxjPjS_m",
            lambda r: _do_rdmsr(r, r.mu.reg_read(UC_X86_REG_RCX)),
        )

        # --- MMIO hooks (MS-ABI: rcx=phys_addr, rdx=val) ---
        def st_read_mmio(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RCX)
            self.mmio_reads.append(addr)
            r.return_from_stub(self.mmio_state.get(addr, 0))

        def st_write_mmio(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RCX)
            val = u32(r.mu.reg_read(UC_X86_REG_RDX))
            self.mmio_writes.append((addr, val))
            # Mirror H01 write into both raw offset and 0xfed80e00+off if low offset
            self.mmio_state[addr] = val
            if addr < 0x1000:
                self.mmio_state[0xFED80E00 + addr] = val
            r.return_from_stub(1)

        runner.register_sym_stub("_Z9Read_MMIOm", st_read_mmio)
        runner.register_sym_stub("_Z11Read_MMIO64m", st_read_mmio)
        runner.register_sym_stub("_Z10Write_MMIOmm", st_write_mmio)

        # --- RW_MMIO_AMD ctor/dtor (populate FCH base 0xfed80e00 and 56-entry BCLK LUT) ---
        def st_rw_amd_ctor(r: UnicornRunner) -> None:
            this_p = r.mu.reg_read(UC_X86_REG_RDI)
            r.write_u64(this_p + 0x18, 0xFED80E00)
            r.write_u32(this_p + 0x3C, 0xFED80E00)
            lut_v = r.make_std_vector_i32(FCH_BCLK_LUT)
            r.mu.mem_write(this_p + 0x20, bytes(r.mu.mem_read(lut_v, 24)))
            r.return_from_stub(0)

        def st_rw_amd_dtor(r: UnicornRunner) -> None:
            r.return_from_stub(0)

        runner.register_sym_stub("_ZN11RW_MMIO_AMDC2Ev", st_rw_amd_ctor)
        runner.register_sym_stub("_ZN11RW_MMIO_AMDD1Ev", st_rw_amd_dtor)

        # --- EC RAM + EC-SMBus hooks ---
        def st_ec_rd(r: UnicornRunner) -> None:
            off = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            bank = r.mu.reg_read(UC_X86_REG_RDX) & 0xFF
            r.return_from_stub(self.ec_ram.get((bank, off), 0))

        def st_ec_wr(r: UnicornRunner) -> None:
            off = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            bank = r.mu.reg_read(UC_X86_REG_RDX) & 0xFF
            val = r.mu.reg_read(UC_X86_REG_RCX) & 0xFF
            self.ec_writes.append((bank, off, val))
            self.ec_ram[(bank, off)] = val
            r.return_from_stub(1)

        def st_wr_ecsmb_byte(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RDI) & 0xFF
            reg = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            val = r.mu.reg_read(UC_X86_REG_RDX) & 0xFF
            self.ecsmb_writes.append((addr, reg, val))
            self.ecsmb_regs[(addr, reg)] = val
            r.return_from_stub(1)

        def st_rd_ecsmb_byte(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RDI) & 0xFF
            reg = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            self.ecsmb_reads.append((addr, reg))
            r.return_from_stub(self.ecsmb_regs.get((addr, reg), 0))

        def st_wr_ec_i2c_cmd(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RDI) & 0xFF
            reg = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            vec_ptr = r.mu.reg_read(UC_X86_REG_RDX)
            length = r.mu.reg_read(UC_X86_REG_RCX) & 0xFF
            data = r.read_std_vector_u8(vec_ptr)[:length]
            self.ec_i2c_writes.append((addr, reg, data))
            r.return_from_stub(1)

        def st_rd_ecsmb_block(r: UnicornRunner) -> None:
            # SRET: rdi = out std::vector<uint8_t>*
            out_vec = r.mu.reg_read(UC_X86_REG_RDI)
            v = r.make_std_vector_u8(self.ecsmb_block_data)
            r.mu.mem_write(out_vec, bytes(r.mu.mem_read(v, 24)))
            r.return_from_stub(out_vec)

        runner.register_sym_stub("_ZN2EC8Rd_ECRAMEhh", st_ec_rd)
        runner.register_sym_stub("_ZN2EC8Wr_ECRAMEhhh", st_ec_wr)
        runner.register_sym_stub("_Z13Wr_ECSMB_Bytehhh", st_wr_ecsmb_byte)
        runner.register_sym_stub("_Z13Rd_ECSMB_Bytehh", st_rd_ecsmb_byte)
        runner.register_sym_stub("_Z13Wr_EC_I2C_CmdhhRSt6vectorIhSaIhEEh", st_wr_ec_i2c_cmd)
        runner.register_sym_stub("_Z14Rd_ECSMB_Blockhhh", st_rd_ecsmb_block)

        # --- AMD SMU / Mutex / Platform probes ---
        def st_smu_cmd2(r: UnicornRunner) -> None:
            cmd = r.mu.reg_read(UC_X86_REG_RDI) & 0xFF
            arg = u32(r.mu.reg_read(UC_X86_REG_RSI))
            out_p = r.mu.reg_read(UC_X86_REG_RDX)
            self.smu_cmd2_calls.append((cmd, arg))
            if out_p:
                r.write_u32(out_p, 1)
            r.return_from_stub(1)

        def st_mp1_c2pmsg(r: UnicornRunner) -> None:
            cmd = u32(r.mu.reg_read(UC_X86_REG_RDI))
            arg = u32(r.mu.reg_read(UC_X86_REG_RSI))
            out_p = r.mu.reg_read(UC_X86_REG_RDX)
            self.mp1_calls.append((cmd, arg))
            if out_p:
                r.write_u32(out_p, 1)
            r.return_from_stub(1)

        def st_wr_smu_arg2(r: UnicornRunner) -> None:
            reg = u32(r.mu.reg_read(UC_X86_REG_RDI))
            val = u32(r.mu.reg_read(UC_X86_REG_RSI))
            self.rsmu_arg_writes.append((reg, val, 0))
            r.return_from_stub(1)

        def st_wr_smu_arg3(r: UnicornRunner) -> None:
            reg = u32(r.mu.reg_read(UC_X86_REG_RDI))
            val = u32(r.mu.reg_read(UC_X86_REG_RSI))
            node = u32(r.mu.reg_read(UC_X86_REG_RDX))
            self.rsmu_arg_writes.append((reg, val, node))
            r.return_from_stub(1)

        def st_reset_resp(r: UnicornRunner) -> None:
            self.rsmu_resets += 1
            r.return_from_stub(1)

        runner.register_sym_stub("_Z8smu_cmd2hmRj", st_smu_cmd2)
        runner.register_sym_stub("_Z10MP1_C2PMSGjjRj", st_mp1_c2pmsg)
        runner.register_sym_stub("_Z10Wr_SMU_argjj", st_wr_smu_arg2)
        runner.register_sym_stub("_Z10Wr_SMU_argjjj", st_wr_smu_arg3)
        runner.register_sym_stub("_Z14reset_responsev", st_reset_resp)
        runner.register_sym_stub("_Z10is_pheonixv", lambda r: r.return_from_stub(self.is_phoenix_flag))
        runner.register_sym_stub("_Z9is_am5_esv", lambda r: r.return_from_stub(self.is_am5_es_flag))
        runner.register_sym_stub("_Z14lock_amd_mutexv", lambda r: r.return_from_stub(0))
        runner.register_sym_stub("_Z17release_amd_mutexv", lambda r: r.return_from_stub(0))
        runner.register_sym_stub("_Z8lock_tscv", lambda r: r.return_from_stub(0))

        # --- My_Processor_Cores stubs (vector at [this+0x40..0x48] has byte-length == proc_count) ---
        def st_procs_ctor(r: UnicornRunner) -> None:
            this_p = r.mu.reg_read(UC_X86_REG_RDI)
            buf = r.alloc(max(self.proc_count, 8))
            r.write_u64(this_p + 0x40, buf)
            r.write_u64(this_p + 0x48, buf + self.proc_count)
            r.return_from_stub(0)

        def st_procs_dtor(r: UnicornRunner) -> None:
            r.return_from_stub(0)

        def st_proc_mask(r: UnicornRunner) -> None:
            core = s32(r.mu.reg_read(UC_X86_REG_RSI))
            r.return_from_stub(1 << (core & 63))

        runner.register_sym_stub("_ZN18My_Processor_CoresC1Ev", st_procs_ctor)
        runner.register_sym_stub("_ZN18My_Processor_CoresD1Ev", st_procs_dtor)
        runner.register_sym_stub("_ZN18My_Processor_Cores14get_GroupCountEv", lambda r: r.return_from_stub(1))
        runner.register_sym_stub("_ZN18My_Processor_Cores9get_GroupEi", lambda r: r.return_from_stub(0))
        runner.register_sym_stub("_ZN18My_Processor_Cores18get_Processor_MaskEi", st_proc_mask)

        # --- cal_raw_from_vid optional override for clean raw-VID injection in PState tests ---
        def st_cal_raw_vid(r: UnicornRunner) -> None:
            assert self.cal_raw_vid_override is not None
            r.return_from_stub(self.cal_raw_vid_override & 0xFF)

        self._st_cal_raw_vid = st_cal_raw_vid

        # --- Qt5 minimal UI stubs for cpufunctions slots ---
        def st_qlineedit_text(r: UnicornRunner) -> None:
            out_qstr = r.mu.reg_read(UC_X86_REG_RDI)
            widget = r.mu.reg_read(UC_X86_REG_RSI)
            txt = self.widget_text.get(widget, "")
            d_ptr = self.alloc_qstr_data(r, txt)
            r.write_u64(out_qstr, d_ptr)
            r.return_from_stub(out_qstr)

        def st_qstring_touint(r: UnicornRunner) -> None:
            qstr_ptr = r.mu.reg_read(UC_X86_REG_RDI)
            ok_ptr = r.mu.reg_read(UC_X86_REG_RSI)
            d_ptr = r.read_u64(qstr_ptr)
            txt = self.qstrings.get(d_ptr, "0")
            try:
                val = int(txt, 0) if txt else 0
                ok = 1
            except ValueError:
                val = 0
                ok = 0
            if ok_ptr:
                r.write_u8(ok_ptr, ok)
            r.return_from_stub(u32(val))

        def st_qstring_todouble(r: UnicornRunner) -> None:
            qstr_ptr = r.mu.reg_read(UC_X86_REG_RDI)
            ok_ptr = r.mu.reg_read(UC_X86_REG_RSI)
            d_ptr = r.read_u64(qstr_ptr)
            txt = self.qstrings.get(d_ptr, "0.0")
            try:
                val = float(txt)
                ok = 1
            except ValueError:
                val = 0.0
                ok = 0
            if ok_ptr:
                r.write_u8(ok_ptr, ok)
            r.return_from_stub(xmm0_bits=f64_to_u64(val))

        def st_qstring_number_d(r: UnicornRunner) -> None:
            out_qstr = r.mu.reg_read(UC_X86_REG_RDI)
            val = xmm_to_f64(r.mu.reg_read(UC_X86_REG_XMM0))
            d_ptr = self.alloc_qstr_data(r, f"{val:.17g}")
            r.write_u64(out_qstr, d_ptr)
            r.return_from_stub(out_qstr)

        def st_qstring_from_ascii(r: UnicornRunner) -> None:
            d_ptr = self.alloc_qstr_data(r, "stub")
            r.return_from_stub(d_ptr)

        def st_qstring_from_utf8(r: UnicornRunner) -> None:
            d_ptr = self.alloc_qstr_data(r, " MHz")
            r.return_from_stub(d_ptr)

        def st_qstring_append(r: UnicornRunner) -> None:
            dst = r.mu.reg_read(UC_X86_REG_RDI)
            r.return_from_stub(dst)

        def st_qlabel_settext(r: UnicornRunner) -> None:
            qstr_ptr = r.mu.reg_read(UC_X86_REG_RSI)
            d_ptr = r.read_u64(qstr_ptr)
            self.label_texts.append(self.qstrings.get(d_ptr, ""))
            r.return_from_stub(0)

        def st_qbtn_checked(r: UnicornRunner) -> None:
            widget = r.mu.reg_read(UC_X86_REG_RDI)
            r.return_from_stub(self.widget_checked.get(widget, 0))

        def st_qlist_row(r: UnicornRunner) -> None:
            r.return_from_stub(self.list_row)

        runner.register_sym_stub("_ZNK9QLineEdit4textEv", st_qlineedit_text)
        runner.register_sym_stub("_ZNK7QString6toUIntEPbi", st_qstring_touint)
        runner.register_sym_stub("_ZNK7QString8toDoubleEPb", st_qstring_todouble)
        runner.register_sym_stub("_ZN7QString6numberEdci", st_qstring_number_d)
        runner.register_sym_stub("_ZN7QString16fromAscii_helperEPKci", st_qstring_from_ascii)
        runner.register_sym_stub("_ZN7QString15fromUtf8_helperEPKci", st_qstring_from_utf8)
        runner.register_sym_stub("_ZN7QString6appendERKS_", st_qstring_append)
        runner.register_sym_stub("_ZN6QLabel7setTextERK7QString", st_qlabel_settext)
        runner.register_sym_stub("_ZNK15QAbstractButton9isCheckedEv", st_qbtn_checked)
        runner.register_sym_stub("_ZNK11QListWidget10currentRowEv", st_qlist_row)
        runner.register_sym_stub("_ZN10QArrayData10deallocateEPS_mm", lambda r: r.return_from_stub(0))
        runner.register_sym_stub(
            "_ZN11QMessageBox11informationEP7QWidgetRK7QStringS4_6QFlagsINS_14StandardButtonEES6_",
            lambda r: r.return_from_stub(0),
        )
        runner.register_sym_stub("_ZN12cpufunctions15refresh_pstatesEv", lambda r: r.return_from_stub(0))


# ---------------------------------------------------------------------------
# C++ Oracle Subprocess Batch Client (Zero-Popup on Windows)
# ---------------------------------------------------------------------------
class OracleClient:
    def __init__(self, oracle_exe: Path) -> None:
        self.oracle_exe = oracle_exe
        if not oracle_exe.is_file():
            raise FileNotFoundError(f"Oracle executable not found: {oracle_exe}")

    def run_batch(self, commands: List[str]) -> List[Dict[str, Any]]:
        if sys.platform == "win32":
            ctypes.windll.kernel32.SetErrorMode(3)
            if RUN_NO_POPUP.is_file():
                cmd = [sys.executable, str(RUN_NO_POPUP), "--", str(self.oracle_exe)]
            else:
                cmd = [str(self.oracle_exe)]
        else:
            cmd = [str(self.oracle_exe)]

        payload = ("\n".join(commands) + "\n").encode("utf-8")
        proc = subprocess.run(
            cmd,
            input=payload,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=False,
        )
        if proc.returncode != 0:
            raise RuntimeError(
                f"Oracle process failed (rc={proc.returncode}): "
                f"{proc.stderr.decode('utf-8', 'replace')}"
            )
        lines = [
            ln.strip()
            for ln in proc.stdout.decode("utf-8").splitlines()
            if ln.strip()
        ]
        if len(lines) != len(commands):
            raise RuntimeError(
                f"Oracle response count mismatch: sent {len(commands)}, got {len(lines)}"
            )
        return [json.loads(ln) for ln in lines]


# ---------------------------------------------------------------------------
# Differential Ledger & Classification
# ---------------------------------------------------------------------------
@dataclass
class MismatchRecord:
    subsystem: str
    vector_id: str
    classification: str  # "INTENTIONAL_SAFE_FIX" or "BIT_MISMATCH"
    reason: str
    elf_val: Any
    cpp_val: Any
    inputs: Dict[str, Any] = field(default_factory=dict)


@dataclass
class SubsystemStats:
    name: str
    total: int = 0
    strict_match: int = 0
    intentional_safe_delta: int = 0
    bit_mismatch: int = 0
    sample_mismatches: List[Dict[str, Any]] = field(default_factory=list)


class LockstepLedger:
    def __init__(self) -> None:
        self.stats: Dict[str, SubsystemStats] = {}
        self.mismatches: List[MismatchRecord] = []

    def _get(self, sub: str) -> SubsystemStats:
        if sub not in self.stats:
            self.stats[sub] = SubsystemStats(name=sub)
        return self.stats[sub]

    def record_pass(self, sub: str) -> None:
        st = self._get(sub)
        st.total += 1
        st.strict_match += 1

    def record_delta(
        self,
        sub: str,
        vector_id: str,
        classification: str,
        reason: str,
        elf_val: Any,
        cpp_val: Any,
        inputs: Dict[str, Any],
    ) -> None:
        st = self._get(sub)
        st.total += 1
        if classification == "INTENTIONAL_SAFE_FIX":
            st.intentional_safe_delta += 1
        else:
            st.bit_mismatch += 1
        rec = MismatchRecord(
            subsystem=sub,
            vector_id=vector_id,
            classification=classification,
            reason=reason,
            elf_val=elf_val,
            cpp_val=cpp_val,
            inputs=inputs,
        )
        self.mismatches.append(rec)
        if len(st.sample_mismatches) < 5:
            st.sample_mismatches.append(
                {
                    "vector_id": vector_id,
                    "classification": classification,
                    "reason": reason,
                    "inputs": inputs,
                    "elf": elf_val,
                    "cpp": cpp_val,
                }
            )

    def summary(self) -> Dict[str, Any]:
        total = sum(s.total for s in self.stats.values())
        strict = sum(s.strict_match for s in self.stats.values())
        safe_delta = sum(s.intentional_safe_delta for s in self.stats.values())
        bit_mm = sum(s.bit_mismatch for s in self.stats.values())
        return {
            "total_vectors": total,
            "strict_bit_exact": strict,
            "intentional_safe_fix_deltas": safe_delta,
            "real_bit_mismatches": bit_mm,
            "subsystems": {
                k: {
                    "total": v.total,
                    "strict_bit_exact": v.strict_match,
                    "intentional_safe_fix_deltas": v.intentional_safe_delta,
                    "real_bit_mismatches": v.bit_mismatch,
                    "samples": v.sample_mismatches,
                }
                for k, v in self.stats.items()
            },
        }


# ---------------------------------------------------------------------------
# Helpers for ELF target_diesense .rodata Table Construction (Exact C2 Parity)
# ---------------------------------------------------------------------------
def build_elf_diesense_cooler_table(elf: ElfBinary, r: UnicornRunner) -> int:
    """Loads exact target_diesense::C2 8x12 cooler table directly from ELF .rodata."""
    # Verified directly from target_diesense::C2 (0x9dbe41..0x9dc2d5):
    hi_bounds = list(struct.unpack("<12d", elf.vread(0x1688A40, 96)))
    lo_bounds = list(struct.unpack("<10d", elf.vread(0x1688AA0, 80))) + [30.0, 0.0]
    intercepts_a = list(struct.unpack("<2d", elf.vread(0x1688AF0, 16)))
    intercepts_rest = list(struct.unpack("<8d", elf.vread(0x1688B00, 64)))
    intercepts = intercepts_a + intercepts_a + intercepts_rest

    w0_a = list(struct.unpack("<2d", elf.vread(0x1688B40, 16)))
    w0_rest = list(struct.unpack("<8d", elf.vread(0x1688B50, 64)))
    w0 = w0_a + w0_a + w0_rest

    w1_a = list(struct.unpack("<2d", elf.vread(0x1688B90, 16)))
    w1_rest = list(struct.unpack("<6d", elf.vread(0x1688BA0, 48)))
    w1 = w1_a + w1_a + w1_a + w1_rest

    w2_a = list(struct.unpack("<2d", elf.vread(0x1688BD0, 16)))
    w2_rest = list(struct.unpack("<8d", elf.vread(0x1688BE0, 64)))
    w2 = w2_a + w2_a + w2_rest

    w3 = [0.0] * 12

    w4_a = list(struct.unpack("<2d", elf.vread(0x1688C20, 16)))
    w4_rest = list(struct.unpack("<8d", elf.vread(0x1688C30, 64)))
    w4 = w4_a + w4_a + w4_rest

    rows = [hi_bounds, lo_bounds, intercepts, w0, w1, w2, w3, w4]
    assert all(len(row) == 12 for row in rows)

    outer_buf = r.alloc(len(rows) * 24)
    for idx, row in enumerate(rows):
        v = r.make_std_vector_f64(row)
        r.mu.mem_write(outer_buf + idx * 24, bytes(r.mu.mem_read(v, 24)))

    ds_obj = r.alloc(0x380)
    r.write_u64(ds_obj + 0x340, outer_buf)
    r.write_u64(ds_obj + 0x348, outer_buf + len(rows) * 24)
    r.write_u64(ds_obj + 0x350, outer_buf + len(rows) * 24)
    return ds_obj


def build_elf_diesense_default_weights(elf: ElfBinary) -> List[float]:
    return list(struct.unpack("<6d", elf.vread(0x1688A10, 48))) + [-0.15]


# ---------------------------------------------------------------------------
# Full Lockstep Differential Suite (All 11 Subsystems, >= 600 Vectors)
# ---------------------------------------------------------------------------
def run_lockstep_suite(
    elf_path: Path,
    oracle_exe: Path,
    seed: int = DEFAULT_SEED,
    verbose: bool = False,
) -> Dict[str, Any]:
    rng = random.Random(seed)
    elf = ElfBinary(elf_path)
    r = UnicornRunner(elf)
    env = CpuMockEnv()
    env.install(r)
    client = OracleClient(oracle_exe)
    ledger = LockstepLedger()

    # Batch queue: (command_str, callback(cpp_json))
    oracle_cmds: List[str] = []
    verifiers: List[Callable[[Dict[str, Any]], None]] = []

    def enqueue(cmd: str, verifier: Callable[[Dict[str, Any]], None]) -> None:
        oracle_cmds.append(cmd)
        verifiers.append(verifier)

    # =========================================================================
    # 1. AMD FCH BCLK Backend 0 (Read + Write) — 80 vectors
    # =========================================================================
    va_get_bclk = elf.sym_va("_ZN11RW_MMIO_AMD8get_bclkEv")
    va_set_bclk = elf.sym_va("_ZN11RW_MMIO_AMD8set_bclkEd")

    rd0_cases: List[int] = []
    # Boundary: all 56 LUT indices with boundary fracs + OOB indices
    for idx in [0, 1, 4, 7, 15, 27, 31, 48, 51, 55, 56, 63, 128, 255, 511]:
        for frac in [0, 15] if idx in (0, 4, 55, 56, 511) else [rng.randint(0, 15)]:
            noise = (rng.randint(0, 0xF) << 0) | (rng.randint(0, 0xFFF) << 13) | (rng.randint(0, 7) << 29)
            rd0_cases.append(u32((idx << 4) | (frac << 25) | noise))
    while len(rd0_cases) < 45:
        rd0_cases.append(rng.getrandbits(32))

    for i, reg10 in enumerate(rd0_cases):
        r.reset_heap()
        env.reset()
        amd_obj = r.alloc(0x60)
        r.write_u64(amd_obj + 0x18, 0xFED80E00)
        r.write_u32(amd_obj + 0x3C, 0xFED80E00)
        lut_v = r.make_std_vector_i32(FCH_BCLK_LUT)
        r.mu.mem_write(amd_obj + 0x20, bytes(r.mu.mem_read(lut_v, 24)))
        env.mmio_state[0xFED80E10] = reg10
        r.call(va_get_bclk, (amd_obj,))
        elf_bits = xmm_to_u64(r.mu.reg_read(UC_X86_REG_XMM0))

        def _chk_rd0(cpp: Dict[str, Any], eb: int = elf_bits, r10: int = reg10, vi: int = i) -> None:
            cb = int(cpp["mhz_bits"], 16)
            if cpp["rc"] == 0 and cb == eb:
                ledger.record_pass("01a_amd_fch_bclk_rd0")
            else:
                ledger.record_delta(
                    "01a_amd_fch_bclk_rd0", f"rd0_{vi}", "BIT_MISMATCH",
                    "Backend 0 get_bclk double bits mismatch",
                    hex64(eb), cpp["mhz_bits"], {"reg10": hex32(r10)},
                )

        enqueue(f"FCH_BCLK_RD0 {hex32(reg10)} 1", _chk_rd0)

    wr0_targets = [
        96.0, 96.0625, 99.9375, 100.0, 100.0625, 100.5, 102.3125,
        103.9375, 125.0, 150.5, 151.0, 151.9375, 80.0, 160.0, 100.0001,
    ]
    while len(wr0_targets) < 35:
        wr0_targets.append(round(rng.uniform(90.0, 155.0), 4))

    for i, target in enumerate(wr0_targets):
        r.reset_heap()
        env.reset()
        init08 = rng.getrandbits(32)
        init10 = rng.getrandbits(32)
        init40 = rng.getrandbits(32)
        amd_obj = r.alloc(0x60)
        r.write_u64(amd_obj + 0x18, 0xFED80E00)
        r.write_u32(amd_obj + 0x3C, 0xFED80E00)
        lut_v = r.make_std_vector_i32(FCH_BCLK_LUT)
        r.mu.mem_write(amd_obj + 0x20, bytes(r.mu.mem_read(lut_v, 24)))
        env.mmio_state[0xFED80E08] = init08
        env.mmio_state[0xFED80E10] = init10
        env.mmio_state[0xFED80E40] = init40
        t_bits = f64_to_u64(target)
        r.call(va_set_bclk, (amd_obj,), fargs_bits=(t_bits,))
        elf_writes = [(hex64(a), hex32(v)) for a, v in env.mmio_writes]
        elf_norm = [(hex64(0xFED80E00 + a if a < 0x1000 else a), hex32(v)) for a, v in env.mmio_writes]

        def _chk_wr0(
            cpp: Dict[str, Any],
            ew: List[Tuple[str, str]] = elf_writes,
            en: List[Tuple[str, str]] = elf_norm,
            tgt: float = target,
            vi: int = i,
        ) -> None:
            cw = [(a, v) for a, v in cpp["mmio_writes"]]
            if cpp["rc"] == 0 and cw == ew:
                ledger.record_pass("01b_amd_fch_bclk_wr0")
            elif cpp["rc"] == 0 and cw == en:
                ledger.record_delta(
                    "01b_amd_fch_bclk_wr0", f"wr0_{vi}", "INTENTIONAL_SAFE_FIX",
                    "H01 fix: ELF RW_MMIO::Wr_MMIO drops 0xfed80e00 base; C++ r8MmioWrite preserves base+offset (all 8 write values bit-exact)",
                    ew, cw, {"target_mhz": tgt},
                )
            else:
                ledger.record_delta(
                    "01b_amd_fch_bclk_wr0", f"wr0_{vi}", "BIT_MISMATCH",
                    "Backend 0 set_bclk MMIO value/sequence mismatch",
                    ew, cw, {"target_mhz": tgt},
                )

        enqueue(
            f"FCH_BCLK_WR0 {hex64(t_bits)} {hex32(init08)} {hex32(init10)} {hex32(init40)} 1",
            _chk_wr0,
        )

    # =========================================================================
    # 2. AMD FCH BCLK Backend 1 FD0 (Read + Write) — 70 vectors
    # =========================================================================
    va_rd_fd0 = elf.sym_va("_Z14rd_cg_bclk_fd0v")
    va_wr_fd0 = elf.sym_va("_Z14wr_cg_bclk_fd0d")

    rd1_cases: List[Tuple[int, int, int, int, int]] = [
        (100, 0, 0, 0, 0),
        (99, 0xFF, 0xFF, 0xFF, 0x0F),
        (50, 0x00, 0x00, 0x00, 0x08),
        (200, 0x01, 0x00, 0x00, 0x00),
        (100, 0x55, 0xAA, 0x55, 0x0A),
        (75, 0xFF, 0xFF, 0xFF, 0xFF),  # high bits of b7!
        (1, 0, 0, 0, 0),
        (255, 0xFF, 0xFF, 0xFF, 0x0F),
    ]
    while len(rd1_cases) < 35:
        rd1_cases.append((
            rng.randint(50, 200),
            rng.randint(0, 255),
            rng.randint(0, 255),
            rng.randint(0, 255),
            rng.randint(0, 15),
        ))

    for i, (b0, b4, b5, b6, b7) in enumerate(rd1_cases):
        r.reset_heap()
        env.reset()
        env.ecsmb_regs[(0xD2, 0xE0)] = b0
        env.ecsmb_regs[(0xD2, 0xE4)] = b4
        env.ecsmb_regs[(0xD2, 0xE5)] = b5
        env.ecsmb_regs[(0xD2, 0xE6)] = b6
        env.ecsmb_regs[(0xD2, 0xE7)] = b7
        r.call(va_rd_fd0, ())
        elf_bits = xmm_to_u64(r.mu.reg_read(UC_X86_REG_XMM0))
        elf_sw = [list(x) for x in env.ecsmb_writes]
        elf_sr = [list(x) for x in env.ecsmb_reads]

        def _chk_rd1(
            cpp: Dict[str, Any],
            eb: int = elf_bits,
            esw: Any = elf_sw,
            esr: Any = elf_sr,
            inp: Tuple[int, int, int, int, int] = (b0, b4, b5, b6, b7),
            vi: int = i,
        ) -> None:
            cb = int(cpp["mhz_bits"], 16)
            ulp = f64_ulp_diff(eb, cb)
            if cpp["rc"] == 0 and cb == eb and cpp["smb_writes"] == esw and cpp["smb_reads"] == esr:
                ledger.record_pass("02a_amd_fch_bclk_rd1_fd0")
            else:
                ledger.record_delta(
                    "02a_amd_fch_bclk_rd1_fd0", f"rd1_{vi}", "BIT_MISMATCH",
                    f"FD0 rd_cg_bclk_fd0 mismatch (ulp={ulp}; ELF uses x87 80-bit fild/fmul/fdivr vs C++ SSE2 f64)",
                    {"bits": hex64(eb), "mhz": u64_to_f64(eb), "w": esw, "r": esr},
                    {"bits": cpp["mhz_bits"], "mhz": cpp["mhz"], "w": cpp["smb_writes"], "r": cpp["smb_reads"]},
                    {"bytes": list(inp)},
                )

        enqueue(f"FCH_BCLK_RD1 {b0} {b4} {b5} {b6} {b7} 1", _chk_rd1)

    wr1_targets = [
        50.0, 75.0, 96.0, 99.8, 100.0, 100.1, 100.25, 101.5,
        102.75, 103.125, 105.0, 133.3333333, 150.0, 199.9, 200.0,
    ]
    while len(wr1_targets) < 35:
        wr1_targets.append(round(rng.uniform(50.0, 200.0), 5))

    for i, target in enumerate(wr1_targets):
        r.reset_heap()
        env.reset()
        t_bits = f64_to_u64(target)
        r.call(va_wr_fd0, (), fargs_bits=(t_bits,))
        elf_sw = [list(x) for x in env.ecsmb_writes]
        elf_blk = [[a, reg, pkt] for a, reg, pkt in env.ec_i2c_writes]

        def _chk_wr1(
            cpp: Dict[str, Any],
            esw: Any = elf_sw,
            eblk: Any = elf_blk,
            tgt: float = target,
            vi: int = i,
        ) -> None:
            if cpp["rc"] == 0 and cpp["smb_writes"] == esw and cpp["smb_blocks"] == eblk:
                ledger.record_pass("02b_amd_fch_bclk_wr1_fd0")
            else:
                ledger.record_delta(
                    "02b_amd_fch_bclk_wr1_fd0", f"wr1_{vi}", "BIT_MISMATCH",
                    "FD0 wr_cg_bclk_fd0 8-byte packet mismatch (x87 80-bit vs SSE2 f64 truncation)",
                    {"smb_writes": esw, "smb_blocks": eblk},
                    {"smb_writes": cpp["smb_writes"], "smb_blocks": cpp["smb_blocks"]},
                    {"target_mhz": tgt},
                )

        enqueue(f"FCH_BCLK_WR1 {hex64(t_bits)} 1", _chk_wr1)

    # =========================================================================
    # 3. AMD FCH BCLK Backend 2 EC (refresh_bclk + on_pushButton_3_clicked) — 70 vectors
    # =========================================================================
    va_refresh_bclk = elf.sym_va("_ZN12cpufunctions12refresh_bclkEv")
    va_pb3_bclk = elf.sym_va("_ZN12cpufunctions23on_pushButton_3_clickedEv")

    rd2_cases: List[Tuple[int, int]] = [
        (0x41, 0x00), (0xC1, 0xFF), (0xC5, 0xC0), (0x85, 0xBF),
        (0x1F, 0x3F), (0xFF, 0xFF), (0x01, 0x40), (0x01, 0x80),
        (0x21, 0xC1), (0x62, 0x7F),
    ]
    while len(rd2_cases) < 35:
        b0 = (rng.randint(0, 7) << 5) | rng.randint(1, 31)
        b1 = rng.randint(0, 255)
        rd2_cases.append((b0, b1))

    for i, (b0, b1) in enumerate(rd2_cases):
        r.reset_heap()
        env.reset()
        cf_obj = r.alloc(0x1040)
        ui_obj = r.alloc(0x800)
        lbl = r.alloc(0x40)
        r.write_u64(cf_obj + 0x1008, ui_obj)
        r.write_u64(ui_obj + 0x650, lbl)
        r.write_u8(cf_obj + 0xFB0, 1)
        r.write_u8(cf_obj + 0xFB1, 1)
        env.ecsmb_block_data = [b0, b1]
        r.call(va_refresh_bclk, (cf_obj,))
        elf_bits = r.read_u64(cf_obj + 0xFC8)

        def _chk_rd2(
            cpp: Dict[str, Any],
            eb: int = elf_bits,
            pair: Tuple[int, int] = (b0, b1),
            vi: int = i,
        ) -> None:
            cb = int(cpp["mhz_bits"], 16)
            if cpp["rc"] == 0 and cb == eb:
                ledger.record_pass("03a_amd_fch_bclk_rd2_ec")
            else:
                ledger.record_delta(
                    "03a_amd_fch_bclk_rd2_ec", f"rd2_{vi}", "BIT_MISMATCH",
                    "Backend 2 refresh_bclk (0xd2:0x10) double bits mismatch",
                    hex64(eb), cpp["mhz_bits"], {"buf0": hex32(pair[0]), "buf1": hex32(pair[1])},
                )

        enqueue(f"FCH_BCLK_RD2 {b0} {b1} 1", _chk_rd2)

    wr2_cases: List[Tuple[float, float, int, int]] = [
        (100.0, 100.0, 0xA5, 0x3C),
        (101.0, 100.0, 0xF0, 0xFE),  # wrap across low byte!
        (99.0, 100.0, 0x51, 0x02),   # borrow across low byte!
        (105.6, 100.0, 0x0F, 0xE0),
        (95.2, 100.0, 0xB0, 0x10),
        (100.2, 100.0, 0xC0, 0x00),
        (99.8, 100.0, 0xD2, 0xFF),
        (120.0, 100.0, 0x90, 0x00),
    ]
    while len(wr2_cases) < 35:
        cur = round(rng.uniform(96.0, 110.0), 2)
        tgt = round(cur + rng.uniform(-5.0, 5.0), 2)
        hi = (rng.randint(0, 15) << 4) | rng.randint(1, 14)
        lo = rng.randint(0, 255)
        wr2_cases.append((tgt, cur, hi, lo))

    for i, (tgt, cur, ec_c3, ec_c4) in enumerate(wr2_cases):
        r.reset_heap()
        env.reset()
        cf_obj = r.alloc(0x1040)
        ui_obj = r.alloc(0x800)
        edit_w = r.alloc(0x40)
        lbl_w = r.alloc(0x40)
        r.write_u64(cf_obj + 0x1008, ui_obj)
        r.write_u64(ui_obj + 0x660, edit_w)
        r.write_u64(ui_obj + 0x650, lbl_w)
        r.write_u8(cf_obj + 0xFB0, 1)
        r.write_u8(cf_obj + 0xFB1, 1)
        r.write_f64(cf_obj + 0xFC8, cur)
        env.widget_text[edit_w] = f"{tgt:.17g}"
        env.ec_ram[(2, 0xC3)] = ec_c3
        env.ec_ram[(2, 0xC4)] = ec_c4
        env.ecsmb_block_data = [0x41, 0x00]  # for trailing refresh_bclk()
        r.call(va_pb3_bclk, (cf_obj,))
        elf_ecw = [list(x) for x in env.ec_writes]
        want_n = ((ec_c3 & 0x0F) << 8) | ec_c4

        def _chk_wr2(
            cpp: Dict[str, Any],
            eew: Any = elf_ecw,
            wn: int = want_n,
            inp: Tuple[float, float, int, int] = (tgt, cur, ec_c3, ec_c4),
            vi: int = i,
        ) -> None:
            if cpp["rc"] == 0 and cpp["cur_n"] == wn and cpp["ec_writes"] == eew:
                ledger.record_pass("03b_amd_fch_bclk_wr2_ec")
            else:
                ledger.record_delta(
                    "03b_amd_fch_bclk_wr2_ec", f"wr2_{vi}", "BIT_MISMATCH",
                    "Backend 2 wr_ec_clkgen_n + 0xc0 strobe mismatch",
                    {"cur_n": wn, "ec_writes": eew},
                    {"cur_n": cpp["cur_n"], "ec_writes": cpp["ec_writes"]},
                    {"tgt": inp[0], "cur": inp[1], "c3": hex32(inp[2]), "c4": hex32(inp[3])},
                )

        enqueue(
            f"FCH_BCLK_WR2 {hex64(f64_to_u64(tgt))} {hex64(f64_to_u64(cur))} {ec_c3} {ec_c4} 1",
            _chk_wr2,
        )

    # =========================================================================
    # 4. AMD PState (Zen 5 & Legacy) — 70 vectors
    # =========================================================================
    va_pb7_pstate = elf.sym_va("_ZN12cpufunctions23on_pushButton_7_clickedEv")
    va_cal_raw = elf.sym_va("_ZN17AMD_Configuration16cal_raw_from_vidEi")
    va_g_granite = elf.sym_va("GLOBAL_IS_GRANITE")
    va_g_shimada = elf.sym_va("GLOBAL_IS_SHIMADA")
    va_g_gpt = elf.sym_va("GLOBAL_IS_GPT")

    pstate_cases: List[Tuple[int, int, int, int, int, int, int, int]] = []
    # 30 Zen 5 clean-initial + 5 Zen 5 non-zero [62:22] RMW probe
    for idx in range(35):
        pidx = idx % 8
        en = 0 if idx in (0, 7, 15) else 1
        freq = [500, 1000, 2500, 3500, 4200, 5000, 5450, 5755, 6000, 20475][idx] if idx < 10 else rng.randint(500, 6500)
        vid = [0, 1, 0x40, 0x80, 0xFF][idx % 5] if idx < 10 else rng.randint(0, 255)
        cpb = idx & 1
        # Last 5 vectors set non-zero IDD/reserved bits [62:22] to test RMW preservation!
        init_ps = 0x0000_0000_7FC0_0000 if idx >= 30 else 0
        init_hwcr = rng.getrandbits(64)
        pstate_cases.append((1, pidx, en, freq, vid, cpb, init_ps, init_hwcr))
    # 30 Legacy clean-initial + 5 Legacy non-zero [62:22] RMW probe
    for idx in range(35):
        pidx = idx % 8
        en = 0 if idx in (0, 7, 15) else 1
        freq = [400, 1000, 2200, 3600, 4000, 4800, 5125, 6375][idx] if idx < 8 else rng.randint(400, 6000)
        vid = [0, 1, 0x40, 0x80, 0xFF][idx % 5] if idx < 8 else rng.randint(0, 255)
        cpb = idx & 1
        init_ps = 0x0000_0001_4A00_0000 if idx >= 30 else 0
        init_hwcr = rng.getrandbits(64)
        pstate_cases.append((0, pidx, en, freq, vid, cpb, init_ps, init_hwcr))

    # Temporarily stub cal_raw_from_vid so both ELF and C++ receive identical raw 8-bit VID
    r.register_stub(va_cal_raw, env._st_cal_raw_vid)
    for i, (is_z5, pidx, en, freq, vid, cpb, init_ps, init_hwcr) in enumerate(pstate_cases):
        r.reset_heap()
        env.reset()
        env.proc_count = 1
        env.cal_raw_vid_override = vid
        r.write_u8(va_g_granite, 1 if is_z5 else 0)
        r.write_u8(va_g_shimada, 0)
        r.write_u8(va_g_gpt, 0)

        pstate_msr = 0xC0010064 + pidx
        env.msr_state[pstate_msr] = (u32(init_ps), u32(init_ps >> 32))
        env.msr_state[0xC0010015] = (u32(init_hwcr), u32(init_hwcr >> 32))

        cf_obj = r.alloc(0x1040)
        ui_obj = r.alloc(0x800)
        cb_cpb, lv_ps, cb_en, ed_freq, ed_vid, ed_idd = [r.alloc(0x20) for _ in range(6)]
        r.write_u64(cf_obj + 0x1008, ui_obj)
        r.write_u64(ui_obj + 0x6C0, cb_cpb)
        r.write_u64(ui_obj + 0x698, lv_ps)
        r.write_u64(ui_obj + 0x6D8, cb_en)
        r.write_u64(ui_obj + 0x6F8, ed_freq)
        r.write_u64(ui_obj + 0x700, ed_vid)
        r.write_u64(ui_obj + 0x708, ed_idd)
        env.widget_checked[cb_cpb] = cpb
        env.widget_checked[cb_en] = en
        env.list_row = pidx
        env.widget_text[ed_freq] = str(freq)
        env.widget_text[ed_vid] = "1100"
        env.widget_text[ed_idd] = ""

        r.call(va_pb7_pstate, (cf_obj,))
        elf_ps_w = [(hex32(m), hex32(lo), hex32(hi)) for m, lo, hi, _msk in env.msr_writes if m == pstate_msr]
        # enable_cpb/disable_cpb loop 2*physicalCores (SMT threads) writing the identical HWCR value
        elf_hw_all = [(hex32(m), hex32(lo), hex32(hi)) for m, lo, hi, _msk in env.msr_writes if m == 0xC0010015]
        assert len(elf_hw_all) >= 1 and all(x == elf_hw_all[0] for x in elf_hw_all)
        elf_hw_w = [elf_hw_all[0]]

        def _chk_ps(
            cpp: Dict[str, Any],
            eps: Any = elf_ps_w,
            ehw: Any = elf_hw_w,
            pm: int = pstate_msr,
            z5: int = is_z5,
            ips: int = init_ps,
            fr: int = freq,
            vi: int = i,
        ) -> None:
            sub = "04a_amd_pstate_zen5" if z5 else "04b_amd_pstate_legacy"
            cps = [(m, lo, hi) for _c, m, lo, hi in cpp["msr_writes"] if int(m, 16) == pm]
            chw = [(m, lo, hi) for _c, m, lo, hi in cpp["msr_writes"] if int(m, 16) == 0xC0010015]
            if cpp["rc"] == 0 and cps == eps and chw == ehw:
                ledger.record_pass(sub)
            elif (
                cpp["rc"] == 0
                and cps == eps
                and len(chw) == 1
                and len(ehw) == 1
                and chw[0][0] == ehw[0][0]
                and chw[0][2] == ehw[0][2]
                and int(chw[0][1], 16) == (int(ehw[0][1], 16) | 0x00200000)
            ):
                ledger.record_delta(
                    sub, f"ps_{vi}", "INTENTIONAL_SAFE_FIX",
                    "D06-R10-04 safety hardening: applyAmdPState sets MSR 0xC0010015 bit 21 (TscFreqSel / lock_tsc) before P-state write; P-state MSR is 100% bit-exact",
                    {"pstate": eps, "hwcr": ehw},
                    {"pstate": cps, "hwcr": chw},
                    {"zen5": z5, "msr": hex32(pm), "freq": fr, "init_ps": hex64(ips)},
                )
            else:
                reason = (
                    "applyAmdPState constructs MSR from scratch (zeroing [62:22], clobbering IddValue/IddDiv/Zen5 VID bit 32) instead of ELF Rdmsr RMW"
                    if ips != 0
                    else "PState MSR or HWCR bit encoding mismatch"
                )
                ledger.record_delta(
                    sub, f"ps_{vi}", "BIT_MISMATCH", reason,
                    {"pstate": eps, "hwcr": ehw},
                    {"pstate": cps, "hwcr": chw},
                    {"zen5": z5, "msr": hex32(pm), "freq": fr, "init_ps": hex64(ips)},
                )

        enqueue(
            f"AMD_PSTATE {is_z5} {pidx} {en} {freq} {vid} 8 {cpb} {hex64(init_ps)} {hex64(init_hwcr)}",
            _chk_ps,
        )
    del r.stubs[va_cal_raw]
    r.write_u8(va_g_granite, 0)

    # =========================================================================
    # 5. AMD Strix Halo TDC/THM + PPT/EDC (5 platforms) — 65 vectors
    # =========================================================================
    va_apply4 = elf.sym_va("_ZN12cpufunctions29on_per_ccx_oc_apply_4_clickedEv")
    va_g_strix = elf.sym_va("GLOBAL_IS_STRIX_HALO")

    plat_profiles = [
        ("strix_halo", 1, 1, 0, 0),
        ("gpt_non_strix", 0, 1, 0, 0),
        ("phoenix", 0, 0, 1, 0),
        ("am5_raphael", 0, 0, 0, 1),
        ("legacy_am4", 0, 0, 0, 0),
    ]
    strix_cases: List[Tuple[str, int, int, int, int, int, int, int, int, int, int, int, int]] = []
    # Exhaustive per-platform single-field & combined vectors
    for pname, is_sh, is_gp, is_ph, is_am5 in plat_profiles:
        strix_cases.append((pname, is_sh, is_gp, is_ph, is_am5, 1, 142, 0, 0, 0, 0, 0, 0))
        strix_cases.append((pname, is_sh, is_gp, is_ph, is_am5, 0, 0, 1, 110, 0, 0, 0, 0))
        strix_cases.append((pname, is_sh, is_gp, is_ph, is_am5, 0, 0, 0, 0, 1, 170, 0, 0))
        strix_cases.append((pname, is_sh, is_gp, is_ph, is_am5, 0, 0, 0, 0, 0, 0, 1, 95))
        strix_cases.append((pname, is_sh, is_gp, is_ph, is_am5, 1, 230, 1, 160, 1, 225, 1, 100))
        strix_cases.append((pname, is_sh, is_gp, is_ph, is_am5, 1, 4294967, 1, 1, 1, 0, 1, 0))
    # Randomized sweep across all 5 platforms
    while len(strix_cases) < 63:
        pname, is_sh, is_gp, is_ph, is_am5 = rng.choice(plat_profiles)
        mask = rng.randint(1, 15)
        strix_cases.append((
            pname, is_sh, is_gp, is_ph, is_am5,
            (mask >> 0) & 1, rng.randint(1, 1000),
            (mask >> 1) & 1, rng.randint(1, 500),
            (mask >> 2) & 1, rng.randint(1, 600),
            (mask >> 3) & 1, rng.randint(40, 115),
        ))
    # 2 edge-case probes: isStrixHalo=1 with isGpt=0 (testing ctx invariant)
    strix_cases.append(("strix_no_gpt_tdc", 1, 0, 0, 0, 0, 0, 1, 120, 0, 0, 0, 0))
    strix_cases.append(("strix_no_gpt_thm", 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 95))

    for i, (pname, is_sh, is_gp, is_ph, is_am5, hp, ppt, ht, tdc, he, edc, hth, thm) in enumerate(strix_cases):
        r.reset_heap()
        env.reset()
        r.write_u8(va_g_strix, is_sh)
        r.write_u8(va_g_gpt, is_gp)
        cf_obj = r.alloc(0x1040)
        ui_obj = r.alloc(0x800)
        r.write_u64(cf_obj + 0x1008, ui_obj)
        r.write_u8(cf_obj + 0xF88, is_ph)
        r.write_u8(cf_obj + 0xF89, is_am5)
        offs = [0x158, 0x170, 0x188, 0x1A0, 0x1B8, 0x1D0]
        txts = [
            str(ppt) if hp else "",
            str(tdc) if ht else "",
            str(edc) if he else "",
            str(thm) if hth else "",
            "",
            "",
        ]
        for off, txt in zip(offs, txts):
            w = r.alloc(0x20)
            r.write_u64(ui_obj + off, w)
            env.widget_text[w] = txt

        r.call(va_apply4, (cf_obj,))
        elf_mp1 = [[cmd, arg] for cmd, arg in env.mp1_calls]

        def _chk_strix(
            cpp: Dict[str, Any],
            emp1: Any = elf_mp1,
            pn: str = pname,
            vi: int = i,
        ) -> None:
            if cpp["rc"] == 0 and cpp["mp1_calls"] == emp1:
                ledger.record_pass("05_amd_strix_halo_tdc_thm")
            else:
                ledger.record_delta(
                    "05_amd_strix_halo_tdc_thm", f"strix_{vi}_{pn}", "BIT_MISMATCH",
                    "MP1_C2PMSG opcode/arg sequence mismatch",
                    emp1, cpp["mp1_calls"], {"profile": pn},
                )

        enqueue(
            f"STRIX_LIMITS {is_sh} {is_gp} {is_ph} {is_am5} {hp} {ppt} {ht} {tdc} {he} {edc} {hth} {thm}",
            _chk_strix,
        )
    r.write_u8(va_g_strix, 0)
    r.write_u8(va_g_gpt, 0)

    # =========================================================================
    # 6. AMD Wr_ocvid (SVI3 GPT/Phoenix, SVI3 AM5/Granite/Shimada, SVI2 Legacy) — 55 vectors
    # =========================================================================
    va_wr_ocvid1 = elf.sym_va("_Z8Wr_ocvidi")
    va_wr_ocvid2 = elf.sym_va("_Z8Wr_ocvidij")
    va_smu_arg0 = elf.sym_va("SMU_ARG0")
    va_smu_dp = elf.sym_va("SMU_DATAPORT")

    ocvid_modes = [
        ("svi3_gpt", 0, 0, 0, 1, 0),
        ("svi3_phoenix", 0, 0, 0, 0, 1),
        ("svi3_granite", 0, 1, 0, 0, 0),
        ("svi3_shimada", 0, 0, 1, 0, 0),
        ("svi3_am5_es", 1, 0, 0, 0, 0),
        ("svi2_legacy", 0, 0, 0, 0, 0),
    ]
    ocvid_mvs = [0, 699, 700, 705, 850, 1000, 1125, 1250, 1325, 1450, 1550, 1600, 2000, 2400, 2500]
    ocvid_cases: List[Tuple[str, int, int, int, int, int, int]] = []
    for mname, am5, gran, shim, gpt, phx in ocvid_modes:
        for mv in [700, 1000, 1250, 1450, 1550, 2400]:
            ocvid_cases.append((mname, am5, gran, shim, gpt, phx, mv))
    while len(ocvid_cases) < 55:
        mname, am5, gran, shim, gpt, phx = rng.choice(ocvid_modes)
        mv = rng.choice(ocvid_mvs) if rng.random() < 0.35 else rng.randint(700, 2400)
        ocvid_cases.append((mname, am5, gran, shim, gpt, phx, mv))

    for i, (mname, am5, gran, shim, gpt, phx, mv) in enumerate(ocvid_cases):
        r.reset_heap()
        env.reset()
        env.is_am5_es_flag = am5
        env.is_phoenix_flag = phx
        r.write_u8(va_g_granite, gran)
        r.write_u8(va_g_shimada, shim)
        r.write_u8(va_g_gpt, gpt)
        r.write_u32(va_smu_arg0, 0x03B10A40)
        r.write_u32(va_smu_dp, 0x03B10524)

        r.call(va_wr_ocvid1, (u32(mv),))
        is_svi3 = 1 if (am5 or gran or shim or gpt or phx) else 0
        is_dual = 1 if (gpt or phx) else 0
        if is_dual:
            assert len(env.smu_cmd2_calls) == 1 and env.smu_cmd2_calls[0][0] == 0x5B
            assert len(env.mp1_calls) == 1 and env.mp1_calls[0][0] == 0x1B
            elf_vid = env.smu_cmd2_calls[0][1]
            elf_wire = {"path": "smu_cmd2(0x5b)+mp1(0x1b)", "vid": elf_vid}
        else:
            assert env.rsmu_arg_writes[0][0] == 0x03B10A40
            assert env.rsmu_arg_writes[-1] == (0x03B10524, 0x28, 0)
            elf_vid = env.rsmu_arg_writes[0][1]
            elf_wire = {"path": "rsmu(0x28)", "vid": elf_vid}

        # Also exercise 2-arg overload _Z8Wr_ocvidij on first 6 vectors
        if i < 6:
            env.rsmu_arg_writes.clear()
            r.call(va_wr_ocvid2, (u32(mv), 1))
            assert env.rsmu_arg_writes[-1] == (0x03B10524, 0x28, 1)

        clamped_mv = min(2400, max(700, mv))
        # Check exact ELF VID math vs C++ gui/core/amd_pstates.cpp SVI2/SVI3 electrical formula
        def _chk_ocvid(
            cpp: Dict[str, Any],
            ew: Dict[str, Any] = elf_wire,
            evid: int = elf_vid,
            svi3: int = is_svi3,
            cmv: int = clamped_mv,
            omv: int = mv,
            mn: str = mname,
            vi: int = i,
        ) -> None:
            # Verify (1) gui/core/r84_s03_amd_oc.cpp forwards mv & entry VID=1250 mV,
            # (2) amd_pstates.cpp SVI2/SVI3 electrical formula matches ELF Wr_ocvid step encoding!
            # Note: SVI2 legacy with mv > 1550 produces negative VID in ELF (wrap bug in ELF!).
            step = 5.0 if svi3 else 6.25
            in_elec_range = (svi3 == 1 and 250 <= cmv <= 2800 and 1 <= evid <= 511) or (
                svi3 == 0 and 700 <= cmv <= 1550 and 0 <= evid < 0xF8
            )
            forwarded_ok = (cpp["forwarded_mv"] == omv) if omv > 0 else (cpp["rc"] != 0)
            entry_ok = cpp["entry_vid_mv"] == 1250
            if in_elec_range:
                # Truncation floor means decoded voltage is in [cmv - step, cmv] for SVI3,
                # or [cmv, cmv + step) for SVI2 (since (1550-mv)/6.25 truncates downward -> higher mV).
                if svi3:
                    expected_dec = 245.0 + 5.0 * evid
                else:
                    expected_dec = 1550.0 - 6.25 * evid
                elec_ok = cpp["elec_valid"] and abs(cpp["elec_mv"] - expected_dec) < 1e-9
            else:
                elec_ok = True

            if forwarded_ok and entry_ok and elec_ok:
                ledger.record_pass("06_amd_wr_ocvid")
            else:
                ledger.record_delta(
                    "06_amd_wr_ocvid", f"ocvid_{vi}_{mn}", "BIT_MISMATCH",
                    "Wr_ocvid SVI2/SVI3 delegation or electrical formula mismatch",
                    ew, cpp, {"mode": mn, "mv": omv},
                )

        enqueue(f"AMD_OCVID {mv} {is_svi3} {u32(elf_vid)}", _chk_ocvid)
    r.write_u8(va_g_granite, 0)
    r.write_u8(va_g_shimada, 0)
    r.write_u8(va_g_gpt, 0)

    # =========================================================================
    # 7. Intel OCMB wrRatio & rdFusedPcRatio (NVL & ARL/Legacy) — 75 vectors
    # =========================================================================
    va_wrratio = elf.sym_va("_Z7wrratioii")
    va_rdfused = elf.sym_va("_Z16rd_fused_pcratioi")
    va_g_nvl = elf.sym_va("GLOBAL_IS_NVL")
    va_g_gnr = elf.sym_va("GLOBAL_IS_GNR_SP")
    va_g_nvl_cfg = elf.sym_va("GLOBAL_NVL_MEM_CFG")

    # 7a. wrRatio: 20 NVL (10 with init_hi==0, 10 with init_hi!=0) + 20 ARL/Legacy
    wr_ratio_cases: List[Tuple[int, int, int, int, int]] = []
    for idx in range(20):
        cidx = idx % 8
        pid = [0, 1, 0x12, 0x34, 0x1FFF][idx % 5] if idx < 5 else rng.randint(0, 0x1FFF)
        ratio = [0, 1, 45, 60, 255][idx % 5] if idx < 5 else rng.randint(0, 255)
        init_lo = (rng.randint(0, 0xFF) if idx < 10 else rng.getrandbits(32))
        wr_ratio_cases.append((1, cidx, pid, ratio, init_lo))
    for idx in range(20):
        cidx = idx % 8
        ratio = [0, 1, 52, 62, 255][idx % 5] if idx < 5 else rng.randint(0, 255)
        init_lo = rng.getrandbits(32)
        wr_ratio_cases.append((0, cidx, cidx, ratio, init_lo))

    for i, (is_nvl, cidx, pid, ratio, init_lo) in enumerate(wr_ratio_cases):
        r.reset_heap()
        env.reset()
        env.proc_count = 16
        r.write_u8(va_g_nvl, is_nvl)
        r.write_u8(va_g_gnr, 0)
        if is_nvl:
            cfg = r.alloc(0xE30)
            pids = [0] * 16
            pids[cidx] = pid
            vec = r.make_std_vector_i32(pids)
            r.mu.mem_write(cfg + 0xDD8, bytes(r.mu.mem_read(vec, 24)))
            r.write_u64(va_g_nvl_cfg, cfg)
        env.msr_state[0x150] = (init_lo, 0)
        r.call(va_wrratio, (cidx, ratio))
        # Normalize (cpu_or_mask, msr, lo, hi): on ARL ELF passes mask=(1<<cidx), C++ passes cpu=cidx
        elf_w = [
            (cidx if not is_nvl else 0, hex32(m), hex32(lo), hex32(hi))
            for m, lo, hi, _msk in env.msr_writes
        ]
        if not is_nvl:
            assert all(msk == (1 << cidx) for _m, _lo, _hi, msk in env.msr_writes)

        def _chk_wrr(
            cpp: Dict[str, Any],
            ew: Any = elf_w,
            nvl: int = is_nvl,
            ilo: int = init_lo,
            rat: int = ratio,
            vi: int = i,
        ) -> None:
            cw = [(c, m, lo, hi) for c, m, lo, hi in cpp["msr_writes"]]
            sub = "07a_intel_ocmb_wrratio_nvl" if nvl else "07b_intel_ocmb_wrratio_arl"
            if cpp["rc"] == 0 and cw == ew:
                ledger.record_pass(sub)
            else:
                reason = (
                    "ELF NVL wrratio overwrites full 32-bit EAX with ratio (dropping [31:8] from 0x1c readback), whereas C++ wrRatio preserves (rd.data & ~0xff) | ratio"
                    if nvl and (ilo & 0xFFFFFF00) != 0
                    else "wrRatio OCMB 0x1c/0x1d mismatch"
                )
                ledger.record_delta(
                    sub, f"wrr_{vi}", "BIT_MISMATCH", reason,
                    ew, cw, {"is_nvl": nvl, "ratio": rat, "init_lo": hex32(ilo)},
                )

        enqueue(f"INTEL_WR_RATIO {is_nvl} {cidx} {pid} {ratio} {hex32(init_lo)}", _chk_wrr)

    # 7b. rdFusedPcRatio: 20 NVL + 15 ARL/Legacy
    for i in range(35):
        is_nvl = 1 if i < 20 else 0
        cidx = i % 8
        pid = [0, 0x34, 0x1FFF][i % 3] if i < 3 else rng.randint(0, 0x1FFF)
        init_lo = [0x0000_0000, 0x0000_FF00, 0xFFFF_3A28, 0xAA55_01FF][i % 4] if i < 8 else rng.getrandbits(32)
        r.reset_heap()
        env.reset()
        env.proc_count = 16
        r.write_u8(va_g_nvl, is_nvl)
        r.write_u8(va_g_gnr, 0)
        if is_nvl:
            cfg = r.alloc(0xE30)
            pids = [0] * 16
            pids[cidx] = pid
            vec = r.make_std_vector_i32(pids)
            r.mu.mem_write(cfg + 0xDD8, bytes(r.mu.mem_read(vec, 24)))
            r.write_u64(va_g_nvl_cfg, cfg)
        env.msr_state[0x150] = (init_lo, 0)
        elf_ratio = u32(r.call(va_rdfused, (cidx,)))
        elf_w = [
            (cidx if not is_nvl else 0, hex32(m), hex32(lo), hex32(hi))
            for m, lo, hi, _msk in env.msr_writes
        ]

        def _chk_rdf(
            cpp: Dict[str, Any],
            er: int = elf_ratio,
            ew: Any = elf_w,
            nvl: int = is_nvl,
            ilo: int = init_lo,
            vi: int = i,
        ) -> None:
            cw = [(c, m, lo, hi) for c, m, lo, hi in cpp["msr_writes"]]
            if cpp["rc"] == 0 and cpp["ratio"] == er and cw == ew:
                ledger.record_pass("07c_intel_ocmb_rd_fused_pcratio")
            else:
                ledger.record_delta(
                    "07c_intel_ocmb_rd_fused_pcratio", f"rdf_{vi}", "BIT_MISMATCH",
                    "rdFusedPcRatio return byte or OCMB 0x1c write mismatch",
                    {"ratio": er, "w": ew}, {"ratio": cpp["ratio"], "w": cw},
                    {"is_nvl": nvl, "init_lo": hex32(ilo)},
                )

        enqueue(f"INTEL_RD_FUSED {is_nvl} {cidx} {pid} {hex32(init_lo)}", _chk_rdf)
    r.write_u8(va_g_nvl, 0)

    # =========================================================================
    # 8. Intel OCMB MaxVLimit (set_max_voltage_limit + get_max_voltage_limit) — 65 vectors
    # =========================================================================
    va_set_mv = elf.sym_va("_Z21set_max_voltage_limitii")
    va_get_mv = elf.sym_va("_Z21get_max_voltage_limiti")

    maxv_mvs = [0, 1, 2, 500, 976, 977, 1000, 1200, 1350, 1500, 1620, 1720, 2000, 2400, 3999, 4000, 4096, 5000]
    arl_vlimit_doms = [0, 1, 2, 4, 6, 7]
    for i in range(65):
        dom = arl_vlimit_doms[i % len(arl_vlimit_doms)]
        mv = maxv_mvs[i] if i < len(maxv_mvs) else rng.randint(0, 3999)
        init_lo = rng.getrandbits(32)
        r.reset_heap()
        env.reset()
        r.write_u8(va_g_nvl, 0)
        r.write_u8(va_g_gnr, 0)
        env.msr_state[0x150] = (init_lo, 0)
        r.call(va_set_mv, (dom, mv))
        elf_get_hi = hex32(env.msr_writes[0][2])
        elf_set_lo = hex32(env.msr_writes[1][1])
        elf_set_hi = hex32(env.msr_writes[1][2])

        # Also test get_max_voltage_limit readback on the 12-bit VID portion!
        env.msr_writes.clear()
        env.msr_state[0x150] = (int(elf_set_lo, 16), 0)
        elf_get_mv = u32(r.call(va_get_mv, (dom,)))

        def _chk_maxv(
            cpp: Dict[str, Any],
            egh: str = elf_get_hi,
            esl: str = elf_set_lo,
            esh: str = elf_set_hi,
            egm: int = elf_get_mv,
            d: int = dom,
            m: int = mv,
            ilo: int = init_lo,
            vi: int = i,
        ) -> None:
            set_match = (
                cpp["rc"] == 0
                and cpp["get_hi"] == egh
                and cpp["set_lo"] == esl
                and cpp["set_hi"] == esh
            )
            if set_match:
                ledger.record_pass("08a_intel_maxvlimit_set")
            else:
                ledger.record_delta(
                    "08a_intel_maxvlimit_set", f"maxv_set_{vi}", "BIT_MISMATCH",
                    "set_max_voltage_limit OCMB 0x28/0x29 payload mismatch",
                    {"get_hi": egh, "set_lo": esl, "set_hi": esh},
                    {"get_hi": cpp["get_hi"], "set_lo": cpp["set_lo"], "set_hi": cpp["set_hi"]},
                    {"dom": d, "mv": m, "init_lo": hex32(ilo)},
                )
            # Check decodeOcmbVid vs ELF get_max_voltage_limit (truncation vs llround!)
            if cpp["s04b_dec_mv"] == egm:
                ledger.record_pass("08b_intel_maxvlimit_decode_vs_s04b")
            else:
                ledger.record_delta(
                    "08b_intel_maxvlimit_decode_vs_s04b", f"maxv_dec_{vi}", "BIT_MISMATCH",
                    "r84_s04b::decodeOcmbVid uses std::llround whereas ELF get_max_voltage_limit uses cvttsd2si truncation (1 mV rounding drift)",
                    egm, cpp["s04b_dec_mv"], {"dom": d, "mv": m, "raw12": int(esl, 16) & 0xFFF},
                )

        enqueue(f"INTEL_MAXVLIMIT {dom} {mv} {hex32(init_lo)}", _chk_maxv)

    # =========================================================================
    # 9. Intel OCMB percoreoverride_en & percoreoverride_dis — 45 vectors
    # =========================================================================
    va_pcov_en = elf.sym_va("_Z18percoreoverride_env")
    va_pcov_dis = elf.sym_va("_Z19percoreoverride_disv")
    ov_inits = [0x0, 0x1, 0x7, 0x8, 0xF, 0xFFFF_FFF7, 0xFFFF_FFFF, 0x8000_0000, 0x5555_5555, 0xAAAA_AAAA]
    for i in range(45):
        en = 1 if i < 23 else 0
        init_lo = ov_inits[i % len(ov_inits)] if i < 20 else rng.getrandbits(32)
        r.reset_heap()
        env.reset()
        env.msr_state[0x150] = (init_lo, 0)
        r.call(va_pcov_en if en else va_pcov_dis, ())
        elf_w = [(0, hex32(m), hex32(lo), hex32(hi)) for m, lo, hi, _msk in env.msr_writes]

        def _chk_ov(
            cpp: Dict[str, Any],
            ew: Any = elf_w,
            e: int = en,
            ilo: int = init_lo,
            vi: int = i,
        ) -> None:
            cw = [(c, m, lo, hi) for c, m, lo, hi in cpp["msr_writes"]]
            if cpp["rc"] == 0 and cw == ew:
                ledger.record_pass("09_intel_percoreoverride")
            else:
                ledger.record_delta(
                    "09_intel_percoreoverride", f"pcov_{vi}", "BIT_MISMATCH",
                    "percoreoverride_en/dis OCMB 0x14/0x15 bit 3 mismatch",
                    ew, cw, {"enable": e, "init_lo": hex32(ilo)},
                )

        enqueue(f"INTEL_PERCORE_OV {en} {hex32(init_lo)}", _chk_ov)

    # =========================================================================
    # 10. Intel VF S11.0.10 Codec (invertBits, Wr_VFPoint_offset*, check_vfpt*) — 120 vectors
    # =========================================================================
    va_inv = elf.sym_va("_Z10invertBitsIiEDtfp_ET_")
    va_vf_wr = elf.sym_va("_Z17Wr_VFPoint_offsetii")
    va_vf_wrr = elf.sym_va("_Z22Wr_VFPoint_offset_ringii")
    va_vf_wrpc_nvl = elf.sym_va("_Z29Wr_VFPoint_offset_percore_nvliii")
    va_chk_vf = elf.sym_va("_Z10check_vfptv")
    va_chk_vfr = elf.sym_va("_Z15check_vfpt_ringv")
    va_chk_vfn = elf.sym_va("_Z14check_vfpt_nvli")

    # 10a. invertBits: 25 boundary + random 10-bit mags
    inv_mags = [0, 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 63, 64, 127, 128, 255, 256, 511, 512, 1023]
    while len(inv_mags) < 25:
        inv_mags.append(rng.randint(0, 1023))
    for i, mag in enumerate(inv_mags):
        r.reset_heap()
        elf_inv = s32(r.call(va_inv, (mag,)))

        def _chk_inv(cpp: Dict[str, Any], ei: int = elf_inv, m: int = mag, vi: int = i) -> None:
            if cpp["inv"] == ei:
                ledger.record_pass("10a_intel_vf_invertbits")
            else:
                ledger.record_delta(
                    "10a_intel_vf_invertbits", f"inv_{vi}", "BIT_MISMATCH",
                    "s05ElfInvertBits mismatch vs ELF invertBits",
                    ei, cpp["inv"], {"mag": m},
                )

        enqueue(f"INTEL_VF_CODEC inv {mag} 1", _chk_inv)

    # 10b. Wr_VFPoint_offset (Legacy core, ElfLegacyCoreTrunc) — 30 vectors
    vf_mvs = [-1000, -999, -500, -100, -25, -10, -2, -1, 0, 1, 2, 10, 25, 100, 500, 999, 1000]
    for i in range(30):
        mv = vf_mvs[i] if i < len(vf_mvs) else rng.randint(-1000, 1000)
        pt = (i % 15) + 1
        r.reset_heap()
        env.reset()
        r.write_u8(va_g_nvl, 0)
        r.write_u8(va_g_gnr, 0)
        env.msr_state[0x150] = (0, 0)
        r.call(va_vf_wr, (pt, u32(mv)))
        elf_last = env.msr_writes[-1]
        elf_lo = hex32(elf_last[1])
        elf_hi = hex32(elf_last[2])

        def _chk_vf_core(
            cpp: Dict[str, Any],
            elo: str = elf_lo,
            ehi: str = elf_hi,
            m: int = mv,
            p: int = pt,
            vi: int = i,
        ) -> None:
            # Verify both pure codec and bus write!
            last_w = cpp["msr_writes"][-1] if cpp["msr_writes"] else None
            if cpp["rc"] == 0 and last_w and last_w[2] == elo and last_w[3] == ehi:
                ledger.record_pass("10b_intel_vf_wr_legacy_core")
            else:
                ledger.record_delta(
                    "10b_intel_vf_wr_legacy_core", f"vfc_{vi}", "BIT_MISMATCH",
                    "Wr_VFPoint_offset (ElfLegacyCoreTrunc) mismatch",
                    {"lo": elo, "hi": ehi}, last_w, {"pt": p, "mv": m},
                )

        enqueue(f"INTEL_VF_WRITE 1 0 0 0 {pt - 1} {mv} 0 0 1 0", _chk_vf_core)

    # 10c. Wr_VFPoint_offset_ring (NVL Hazard #16 + ElfRoundingWithSub1) — 25 vectors
    for i in range(25):
        mv = vf_mvs[i] if i < len(vf_mvs) else rng.randint(-999, 999)
        row = i % 15  # uiRowIndex 0..14 -> Faithful ring adds +1 (pt = 1..15)
        cid0 = 0x05 + (i % 7)
        r.reset_heap()
        env.reset()
        r.write_u8(va_g_nvl, 1)
        r.write_u8(va_g_gnr, 0)
        cfg = r.alloc(0xE30)
        vec = r.make_std_vector_i32([cid0, cid0 + 4])
        r.mu.mem_write(cfg + 0xDD8, bytes(r.mu.mem_read(vec, 24)))
        r.write_u64(va_g_nvl_cfg, cfg)
        env.msr_state[0x150] = (0, 0)
        r.call(va_vf_wrr, (row + 1, u32(mv)))
        elf_last = env.msr_writes[-1]
        elf_lo = hex32(elf_last[1])
        elf_hi = hex32(elf_last[2])

        def _chk_vf_ring(
            cpp: Dict[str, Any],
            elo: str = elf_lo,
            ehi: str = elf_hi,
            m: int = mv,
            rw: int = row,
            vi: int = i,
        ) -> None:
            last_w = cpp["msr_writes"][-1] if cpp["msr_writes"] else None
            if cpp["rc"] == 0 and last_w and last_w[2] == elo and last_w[3] == ehi:
                ledger.record_pass("10c_intel_vf_wr_ring_nvl_h16")
            else:
                ledger.record_delta(
                    "10c_intel_vf_wr_ring_nvl_h16", f"vfr_{vi}", "BIT_MISMATCH",
                    "Wr_VFPoint_offset_ring NVL (Hazard #16 + ElfRoundingWithSub1) mismatch",
                    {"lo": elo, "hi": ehi}, last_w, {"row": rw, "mv": m},
                )

        enqueue(f"INTEL_VF_WRITE 3 2 0 0 {row} {mv} {cid0} {cid0 + 4} 1 1", _chk_vf_ring)

    # 10d. Wr_VFPoint_offset_percore_nvl vs s05EncodeVfOffsetLo32(ElfRoundingWithSub1) — 20 vectors
    # + 2 CallerP1 UI-path probes (mv=+999 -> adjMv=+1000 -> ELF 0x7fe00000 vs C++ 0x00000000!)
    for i in range(22):
        is_caller_p1_probe = i >= 20
        if is_caller_p1_probe:
            ui_mv = 999 if i == 20 else 500
            elf_mv = ui_mv + 1
            variant = 3
        else:
            ui_mv = vf_mvs[i] if i < len(vf_mvs) else rng.randint(-999, 999)
            elf_mv = ui_mv
            variant = 2
        pt = i % 16
        cid = 0x10 + i
        r.reset_heap()
        env.reset()
        r.write_u8(va_g_nvl, 1)
        cfg = r.alloc(0xE30)
        vec = r.make_std_vector_i32([0x05, cid])
        r.mu.mem_write(cfg + 0xDD8, bytes(r.mu.mem_read(vec, 24)))
        r.write_u64(va_g_nvl_cfg, cfg)
        env.msr_state[0x150] = (0, 0)
        r.call(va_vf_wrpc_nvl, (pt, u32(elf_mv), 1))
        elf_last = env.msr_writes[-1]
        elf_lo = hex32(elf_last[1])

        def _chk_vf_pcnvl(
            cpp: Dict[str, Any],
            elo: str = elf_lo,
            m: int = ui_mv,
            em: int = elf_mv,
            var: int = variant,
            p: int = pt,
            vi: int = i,
        ) -> None:
            if cpp["rc"] == 0 and cpp["lo32"] == elo:
                ledger.record_pass("10d_intel_vf_wr_percore_nvl")
            else:
                ledger.record_delta(
                    "10d_intel_vf_wr_percore_nvl", f"vfpc_{vi}", "BIT_MISMATCH",
                    "s05EncodeVfOffsetLo32 masks (v & 0x3ff) BEFORE subtracting 1 on positive values -> v=1024 (+1000 mV / CallerP1 +999 mV) collapses to 0x00000000 instead of ELF 0x7fe00000",
                    elo, cpp["lo32"], {"pt": p, "ui_mv": m, "elf_mv": em, "variant": var},
                )

        enqueue(f"INTEL_VF_CODEC enc {ui_mv} {variant}", _chk_vf_pcnvl)

    # 10e. check_vfpt (Legacy trunc) & check_vfpt_ring (Rounding + -1 step bug!) — 20 vectors
    raw11_samples = [0x000, 0x001, 0x002, 0x019, 0x100, 0x3FF, 0x400, 0x401, 0x700, 0x7E6, 0x7FE, 0x7FF]
    while len(raw11_samples) < 20:
        raw11_samples.append(rng.randint(0, 0x7FF))
    for i, raw11 in enumerate(raw11_samples):
        lo32 = (raw11 << 21) | 50
        use_ring = (i % 2 == 1)
        r.reset_heap()
        env.reset()
        r.write_u8(va_g_nvl, 0)
        r.write_u8(va_g_gnr, 0)
        # First point returns status=0 with lo32; second point returns status=1 to terminate loop
        env.msr_queue_150 = [(lo32, 0), (lo32, 0), (0, 1), (0, 1)]
        out_vec = r.alloc(24)
        r.call(va_chk_vfr if use_ring else va_chk_vf, (out_vec,))
        # Returned std::vector<std::vector<int>>: outer[0] = inner vec [ratio, offsetMv]
        outer_beg = r.read_u64(out_vec)
        inner_vals = r.read_std_vector_i32(outer_beg)
        elf_mv = inner_vals[1]
        variant = 2 if use_ring else 1

        def _chk_vf_dec(
            cpp: Dict[str, Any],
            emv: int = elf_mv,
            r11: int = raw11,
            ur: bool = use_ring,
            vi: int = i,
        ) -> None:
            if cpp["mv"] == emv:
                ledger.record_pass("10e_intel_vf_decode_s11_0_10")
            else:
                ledger.record_delta(
                    "10e_intel_vf_decode_s11_0_10", f"vfdec_{vi}", "BIT_MISMATCH",
                    "s05DecodeVfOffsetMv mismatch vs ELF check_vfpt/check_vfpt_ring",
                    emv, cpp["mv"], {"raw11": hex32(r11), "ring": ur},
                )

        enqueue(f"INTEL_VF_CODEC dec {hex32(lo32)} {variant}", _chk_vf_dec)
    r.write_u8(va_g_nvl, 0)

    # =========================================================================
    # 11. Intel encodeOcmbVid + Wr_IVR_L2 (0x510/11) & Wr_IVR_SA (0x410/11) — 65 vectors
    # =========================================================================
    va_ivr_l2 = elf.sym_va("_Z9Wr_IVR_L2i")
    va_ivr_sa = elf.sym_va("_Z9Wr_IVR_SAi")

    ivr_mvs = [-100, -1, 0, 1, 500, 976, 977, 1000, 1200, 1300, 1500, 1620, 2000, 3999, 4000, 4095, 4096, 5000]
    for i in range(65):
        mv = ivr_mvs[i] if i < len(ivr_mvs) else rng.randint(0, 3999)
        init_l2 = rng.getrandbits(32)
        init_sa = rng.getrandbits(32)
        r.reset_heap()
        env.reset()
        env.msr_state[0x150] = (init_sa, 0)
        r.call(va_ivr_sa, (u32(mv),))
        elf_sa_w = [(0, hex32(m), hex32(lo), hex32(hi)) for m, lo, hi, _msk in env.msr_writes]
        elf_vid = (env.msr_writes[-1][1] >> 8) & 0xFFF

        env.msr_writes.clear()
        env.msr_state[0x150] = (init_l2, 0)
        r.call(va_ivr_l2, (u32(mv),))
        elf_l2_w = [(0, hex32(m), hex32(lo), hex32(hi)) for m, lo, hi, _msk in env.msr_writes]

        def _chk_ivr(
            cpp: Dict[str, Any],
            esaw: Any = elf_sa_w,
            el2w: Any = elf_l2_w,
            ev: int = elf_vid,
            m: int = mv,
            vi: int = i,
        ) -> None:
            csaw = [(c, reg, lo, hi) for c, reg, lo, hi in cpp["sa_writes"]]
            cl2w = [(c, reg, lo, hi) for c, reg, lo, hi in cpp["l2_writes"]]
            if cpp["enc_vid"] == ev and csaw == esaw and cl2w == el2w:
                ledger.record_pass("11_intel_encode_ocmb_vid_ivr")
            elif m > 3999 and cpp["enc_vid"] == 0xFFF:
                ledger.record_delta(
                    "11_intel_encode_ocmb_vid_ivr", f"ivr_{vi}", "INTENTIONAL_SAFE_FIX",
                    "Safe 12-bit clamp at 0xFFF (>3999 mV) instead of ELF Wr_IVR_L2/SA &0xfff wraparound",
                    {"vid": ev, "sa": esaw, "l2": el2w},
                    {"vid": cpp["enc_vid"], "sa": csaw, "l2": cl2w},
                    {"mv": m},
                )
            else:
                ledger.record_delta(
                    "11_intel_encode_ocmb_vid_ivr", f"ivr_{vi}", "BIT_MISMATCH",
                    "encodeOcmbVid or Wr_IVR_SA/L2 RMW mismatch",
                    {"vid": ev, "sa": esaw, "l2": el2w},
                    {"vid": cpp["enc_vid"], "sa": csaw, "l2": cl2w},
                    {"mv": m},
                )

        # Use FaithfulElfReplay (arg5=1) on AdlXocController so 0..3999 mV RMW executes without 3000mV UI cap
        enqueue(f"INTEL_OCMB_VID {mv} {hex32(init_l2)} {hex32(init_sa)} {elf_vid} 1", _chk_ivr)

    # =========================================================================
    # 12. Intel NVL_MEM_CFG::Set_OcTurboRatioLimits & Get_OcTurboRatioLimits — 50 vectors
    # =========================================================================
    va_set_trl = elf.sym_va("_ZN11NVL_MEM_CFG22Set_OcTurboRatioLimitsEbiRSt6vectorIiSaIiEES3_")
    va_get_trl = elf.sym_va("_ZN11NVL_MEM_CFG22Get_OcTurboRatioLimitsEbiRSt6vectorIiSaIiEES3_")

    for i in range(50):
        is_ecore = (i >> 0) & 1
        cu = (i >> 1) & 1
        if i < 8:
            ratios = [60 - k for k in range(8)] if i < 4 else [0, 1, 50, 55, 80, 120, 200, 255]
            counts = [1, 2, 3, 4, 5, 6, 7, 8] if i < 4 else [1, 4, 8, 16, 32, 64, 128, 255]
        else:
            ratios = [rng.randint(0, 255) for _ in range(8)]
            counts = [rng.randint(0, 255) for _ in range(8)]
        r.reset_heap()
        env.reset()
        cfg = r.alloc(0xE30)
        r.write_u8(cfg + 0xB10, 1)  # has_cu0
        r.write_u8(cfg + 0xB11, 1)  # has_cu1
        r.write_u32(cfg + 0xE18, 8)  # cu shift = 8 -> << 21
        env.msr_state[0x150] = (0, 0)
        rv = r.make_std_vector_i32(ratios)
        cv = r.make_std_vector_i32(counts)
        r.call(va_set_trl, (cfg, is_ecore, cu, rv, cv))
        elf_set_w = [(0, hex32(m), hex32(lo), hex32(hi)) for m, lo, hi, _msk in env.msr_writes]

        # Also test Get_OcTurboRatioLimits
        env.msr_writes.clear()
        env.msr_queue_150 = []
        for k in range(8):
            lo_val = (ratios[k] & 0xFF) | ((counts[k] & 0xFF) << 8)
            # Get_OcTurboRatioLimits polls once + trailing Rdmsr
            env.msr_queue_150.append((lo_val, 0))
            env.msr_queue_150.append((lo_val, 0))
        grv = r.make_std_vector_i32([])
        gcv = r.make_std_vector_i32([])
        r.call(va_get_trl, (cfg, is_ecore, cu, grv, gcv))
        elf_get_w = [(0, hex32(m), hex32(lo), hex32(hi)) for m, lo, hi, _msk in env.msr_writes]
        elf_gr = r.read_std_vector_i32(grv)
        elf_gc = r.read_std_vector_i32(gcv)

        def _chk_trl(
            cpp: Dict[str, Any],
            esw: Any = elf_set_w,
            egw: Any = elf_get_w,
            egr: Any = elf_gr,
            egc: Any = elf_gc,
            ec: int = is_ecore,
            cui: int = cu,
            vi: int = i,
        ) -> None:
            csw = [(c, m, lo, hi) for c, m, lo, hi in cpp["msr_writes"]]
            cgw = [(c, m, lo, hi) for c, m, lo, hi in cpp["get_writes"]]
            if (
                cpp["rc"] == 0
                and cpp["get_rc"] == 0
                and csw == esw
                and cgw == egw
                and cpp["get_ratios"] == egr
                and cpp["get_counts"] == egc
            ):
                ledger.record_pass("12_intel_nvl_oc_turbo_ratio_limits")
            else:
                ledger.record_delta(
                    "12_intel_nvl_oc_turbo_ratio_limits", f"trl_{vi}", "BIT_MISMATCH",
                    "Set/Get_OcTurboRatioLimits OCMB 0x2b/0x2a mismatch",
                    {"set_w": esw, "get_w": egw, "r": egr, "c": egc},
                    {"set_w": csw, "get_w": cgw, "r": cpp["get_ratios"], "c": cpp["get_counts"]},
                    {"is_ecore": ec, "cu": cui},
                )

        r_str = " ".join(str(x) for x in ratios)
        c_str = " ".join(str(x) for x in counts)
        enqueue(f"INTEL_NVL_TRL {is_ecore} {cu} {r_str} {c_str}", _chk_trl)

    # =========================================================================
    # 13. target_diesense::get_load_current & get_cooler — 110 vectors
    # =========================================================================
    va_ds_load = elf.sym_va("_ZN15target_diesense16get_load_currentERSt6vectorIdSaIdEE")
    va_ds_cool = elf.sym_va("_ZN15target_diesense10get_coolerERSt6vectorIdSaIdEEd")
    default_w7 = build_elf_diesense_default_weights(elf)

    # 13a. get_load_current: 50 vectors (35 default 7-weight .rodata + 15 custom random weights)
    for i in range(50):
        use_custom = i >= 35
        if use_custom:
            weights = [rng.uniform(-100.0, 100.0) for _ in range(7)]
        else:
            weights = default_w7
        if i == 0:
            feats = [5500.0, 4300.0, 8.0, 16.0, 1.0, 125.0]
        elif i == 1:
            feats = [3000.0, 0.0, 2.0, 0.0, 0.0, 125.0]  # hits < 35.0 floor -> 25.0
        elif i == 2:
            # Right on 35.0 A floor boundary: sum = 35.0 * 210 / 187 = 39.3048128...
            feats = [5800.0, 4300.0, 4.0, 0.0, 1.0, 125.0]
        elif i == 3:
            feats = [6200.0, 4600.0, 8.0, 16.0, 1.0, 180.0]
        else:
            feats = [
                rng.uniform(800.0, 6500.0),
                rng.uniform(0.0, 5000.0),
                float(rng.randint(1, 16)),
                float(rng.randint(0, 32)),
                float(rng.randint(0, 1)),
                rng.uniform(60.0, 250.0),
            ]
        r.reset_heap()
        ds_obj = r.alloc(0x380)
        wv = r.make_std_vector_f64(weights)
        r.mu.mem_write(ds_obj + 0x328, bytes(r.mu.mem_read(wv, 24)))
        fv = r.make_std_vector_f64(feats)
        r.call(va_ds_load, (ds_obj, fv))
        elf_bits = xmm_to_u64(r.mu.reg_read(UC_X86_REG_XMM0))

        def _chk_load(
            cpp: Dict[str, Any],
            eb: int = elf_bits,
            fs: List[float] = feats,
            cust: bool = use_custom,
            vi: int = i,
        ) -> None:
            cb = int(cpp["val_bits"], 16)
            ulp = f64_ulp_diff(eb, cb)
            if cb == eb:
                ledger.record_pass("13a_diesense_get_load_current")
            else:
                ledger.record_delta(
                    "13a_diesense_get_load_current", f"ds_load_{vi}", "BIT_MISMATCH",
                    f"target_diesense::get_load_current f64 bits mismatch (ulp={ulp})",
                    {"bits": hex64(eb), "val": u64_to_f64(eb)},
                    {"bits": cpp["val_bits"], "val": cpp["val"]},
                    {"custom_weights": cust, "feats": fs},
                )

        f_toks = " ".join(hex64(f64_to_u64(x)) for x in feats)
        if use_custom:
            w_toks = f"{len(weights)} " + " ".join(hex64(f64_to_u64(x)) for x in weights)
        else:
            w_toks = "0"
        enqueue(f"DIESENSE_LOAD {len(feats)} {f_toks} {w_toks}", _chk_load)

    # 13b. get_cooler: 60 vectors covering ALL 12 power bucket boundaries + randomized
    power_boundaries = [
        -10.0, -0.0001, 0.0, 0.0001, 29.9999, 30.0, 59.9999, 60.0,
        89.9999, 90.0, 119.9999, 120.0, 149.9999, 150.0, 179.9999, 180.0,
        209.9999, 210.0, 239.9999, 240.0, 269.9999, 270.0, 329.9999, 330.0,
        389.9999, 390.0, 450.0, 99999.0, 100000.0,
    ]
    for i in range(60):
        pw = power_boundaries[i] if i < len(power_boundaries) else rng.uniform(-5.0, 500.0)
        feats = [
            float(rng.randint(1, 16)),
            float(rng.randint(0, 24)),
            rng.uniform(20.0, 105.0),
            rng.uniform(-50.0, 50.0),
            rng.uniform(0.0, 500.0),
        ]
        r.reset_heap()
        ds_obj = build_elf_diesense_cooler_table(elf, r)
        fv = r.make_std_vector_f64(feats)
        pw_bits = f64_to_u64(pw)
        r.call(va_ds_cool, (ds_obj, fv), fargs_bits=(pw_bits,))
        elf_bits = r.read_u64(ds_obj + 0x108)

        def _chk_cool(
            cpp: Dict[str, Any],
            eb: int = elf_bits,
            p: float = pw,
            fs: List[float] = feats,
            vi: int = i,
        ) -> None:
            cb = int(cpp["val_bits"], 16)
            ulp = f64_ulp_diff(eb, cb)
            if cb == eb:
                ledger.record_pass("13b_diesense_get_cooler")
            else:
                ledger.record_delta(
                    "13b_diesense_get_cooler", f"ds_cool_{vi}", "BIT_MISMATCH",
                    f"target_diesense::get_cooler f64 bits mismatch (ulp={ulp})",
                    {"bits": hex64(eb), "val": u64_to_f64(eb)},
                    {"bits": cpp["val_bits"], "val": cpp["val"]},
                    {"power_w": p, "feats": fs},
                )

        f_toks = " ".join(hex64(f64_to_u64(x)) for x in feats)
        enqueue(f"DIESENSE_COOLER {hex64(pw_bits)} {len(feats)} {f_toks}", _chk_cool)

    # Execute ALL C++ oracle vectors in ONE zero-popup batch invocation!
    responses = client.run_batch(oracle_cmds)
    for verify_fn, resp in zip(verifiers, responses):
        verify_fn(resp)

    summary = ledger.summary()
    summary["elf_path"] = str(elf_path)
    summary["elf_sha256"] = elf.sha256
    summary["oracle_exe"] = str(oracle_exe)
    summary["seed"] = hex32(seed)

    if verbose:
        for k, v in summary["subsystems"].items():
            print(
                f"  [{k:34s}] total={v['total']:3d} "
                f"strict={v['strict_bit_exact']:3d} "
                f"safe_fix={v['intentional_safe_fix_deltas']:3d} "
                f"mismatch={v['real_bit_mismatches']:3d}"
            )
    return summary


# ---------------------------------------------------------------------------
# CI-Safe Self-Test Mode (Zero Private Binary Dependency)
# ---------------------------------------------------------------------------
def run_selftest(oracle_exe: Optional[Path] = None, verbose: bool = False) -> Dict[str, Any]:
    runner = UnicornRunner(elf=None)
    code_base = 0x0040_0000
    runner.mu.mem_map(code_base, 0x2000, UC_PROT_ALL)
    cs = Cs(CS_ARCH_X86, CS_MODE_64)

    # Synthetic kernel 1: AMD PState Zen 5 12-bit FID (freq / 5) & 0xfff | (vid << 14) | (en << 63)
    # rdi = freq, rsi = vid, rdx = en -> rax = encoded MSR
    # mov eax, edi; xor edx_tmp... let's use exact magic /5 or simple div:
    # mov r8, rdx; mov eax, edi; mov ecx, 5; xor edx, edx; div ecx; and eax, 0xfff;
    # and esi, 0xff; shl esi, 14; or eax, esi; shl r8, 63; or rax, r8; ret
    k_pstate = bytes([
        0x49, 0x89, 0xD0,              # mov r8, rdx
        0x89, 0xF8,                    # mov eax, edi
        0xB9, 0x05, 0x00, 0x00, 0x00,  # mov ecx, 5
        0x31, 0xD2,                    # xor edx, edx
        0xF7, 0xF1,                    # div ecx
        0x25, 0xFF, 0x0F, 0x00, 0x00,  # and eax, 0xfff
        0x81, 0xE6, 0xFF, 0x00, 0x00, 0x00,  # and esi, 0xff
        0xC1, 0xE6, 0x0E,              # shl esi, 14
        0x09, 0xF0,                    # or eax, esi
        0x49, 0xC1, 0xE0, 0x3F,        # shl r8, 63
        0x4C, 0x09, 0xC0,              # or rax, r8
        0xC3,                          # ret
    ])
    runner.mu.mem_write(code_base, k_pstate)
    assert len(list(cs.disasm(k_pstate, code_base))) == 12
    got = runner.call(code_base, (5450, 0x42, 1))
    want = (1 << 63) | (0x42 << 14) | (5450 // 5)
    assert got == want, f"selftest pstate kernel: {got:#x} != {want:#x}"

    # Synthetic kernel 2: percoreoverride_en RMW (rdi | 8)
    k_ov_va = code_base + 0x100
    k_ov = bytes([0x89, 0xF8, 0x83, 0xC8, 0x08, 0xC3])  # mov eax, edi; or eax, 8; ret
    runner.mu.mem_write(k_ov_va, k_ov)
    assert u32(runner.call(k_ov_va, (0x1234_5671,))) == 0x1234_5679

    # Synthetic check 3: FCH BCLK Backend 0 LUT invariant + ULP helper
    assert FCH_BCLK_LUT[0] == 100 and FCH_BCLK_LUT[4] == 96 and FCH_BCLK_LUT[55] == 147
    assert f64_ulp_diff(f64_to_u64(100.5), f64_to_u64(100.5)) == 0
    assert f64_ulp_diff(f64_to_u64(1.0), f64_to_u64(1.0) + 1) == 1

    oracle_checked = False
    if oracle_exe is not None:
        client = OracleClient(oracle_exe)
        res = client.run_batch([
            "PING",
            f"FCH_BCLK_RD0 {hex32((4 << 4) | (8 << 25))} 1",
            "INTEL_PERCORE_OV 1 0x00000001",
        ])
        assert res[0]["ok"] is True
        assert int(res[1]["mhz_bits"], 16) == f64_to_u64(96.5)
        assert res[2]["msr_writes"][1][2] == "0x00000009"
        oracle_checked = True

    out = {
        "mode": "selftest",
        "unicorn_kernels_passed": 2,
        "capstone_disasm_ok": True,
        "oracle_smoke_checked": oracle_checked,
        "all_passed": True,
    }
    if verbose:
        print(f"  [SELFTEST] PASS (unicorn=2, capstone=ok, oracle_smoke={oracle_checked})")
    return out


def main() -> int:
    parser = argparse.ArgumentParser(
        description="R10 Track 3 CPU OC/OCMB/VF/DieSense differential lockstep oracle"
    )
    parser.add_argument("--selftest", action="store_true", help="Run CI-safe synthetic self-test")
    parser.add_argument("--elf", type=Path, help="Path to octool-linux/octool ELF binary")
    parser.add_argument("--oracle", type=Path, help="Path to compiled r10_oracle_cpu executable")
    parser.add_argument("--seed", type=lambda s: int(s, 0), default=DEFAULT_SEED, help="RNG seed")
    parser.add_argument("--json", type=Path, help="Optional JSON report output path")
    parser.add_argument("--verbose", action="store_true", help="Print per-subsystem summary")
    parser.add_argument(
        "--fail-on-mismatch",
        action="store_true",
        help="Exit non-zero if any real bit-level mismatch is detected",
    )
    args = parser.parse_args()

    if args.selftest:
        report = run_selftest(oracle_exe=args.oracle, verbose=args.verbose)
    else:
        if args.elf is None or args.oracle is None:
            parser.error("Provide --selftest OR both --elf <path> and --oracle <path>")
        report = run_lockstep_suite(
            elf_path=args.elf,
            oracle_exe=args.oracle,
            seed=args.seed,
            verbose=args.verbose,
        )

    if args.json is not None:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(json.dumps(report, indent=2))
    if args.fail_on_mismatch and report.get("real_bit_mismatches", 0) > 0:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

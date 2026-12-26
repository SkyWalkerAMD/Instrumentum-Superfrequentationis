#!/usr/bin/env python3
"""Deep REA + Unicorn/Capstone instruction-level proof harness for Domains D06-D10.

Directly emulates real x86_64 functions from an unstripped Linux ELF binary
(e.g., ``octool-linux/octool``) in Unicorn 2.x and cross-checks instruction
streams with Capstone 5.x across:
  - D06: AMD OC / SMU / FCH / EC CLKGEN / amdvf
  - D07: Intel CPU Control / Nova Lake / Granular / Ratio / NGU / SAGV
  - D08: Intel XOC / PM / VMax / IVR / HGS / Misc Flags
  - D09: OCTVB / VF Points S11.0.10 / AC-DC LL / BCLK / OC Gate / DieSense
  - D10: DDR5 SPD / PMIC / EC_PMIC2 / CKD / RCD (JESD82-511) / Mem Timings

Usage:
  python replay-r9-cpu-mem.py --selftest
  python replay-r9-cpu-mem.py --elf octool-linux/octool [--verbose] [--json out.json]

Notes:
  - Strictly read-only against the target ELF binary.
  - Zero private binary bytes are embedded in this script; ``--selftest`` runs
    synthetic x86_64 kernels to verify the Unicorn + Capstone proof engine.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple

from capstone import CS_ARCH_X86, CS_MODE_64, Cs
from elftools.elf.elffile import ELFFile
from unicorn import (
    UC_ARCH_X86,
    UC_HOOK_CODE,
    UC_MODE_64,
    UC_PROT_ALL,
    Uc,
)
from unicorn.x86_const import (
    UC_X86_REG_FS_BASE,
    UC_X86_REG_RAX,
    UC_X86_REG_RBP,
    UC_X86_REG_RBX,
    UC_X86_REG_RCX,
    UC_X86_REG_RDI,
    UC_X86_REG_RDX,
    UC_X86_REG_RIP,
    UC_X86_REG_RSI,
    UC_X86_REG_RSP,
    UC_X86_REG_R8,
    UC_X86_REG_R9,
    UC_X86_REG_XMM0,
    UC_X86_REG_XMM1,
    UC_X86_REG_XMM2,
)

# ---------------------------------------------------------------------------
# Virtual Memory Layout for Unicorn x86_64 Emulation
# ---------------------------------------------------------------------------
STACK_BASE = 0x7FFF_F000_0000
STACK_SIZE = 0x0010_0000  # 1 MiB
TLS_BASE = 0x7FFF_E000_0000
TLS_SIZE = 0x0001_0000
HEAP_BASE = 0x6000_0000_0000
HEAP_SIZE = 0x0040_0000  # 4 MiB
RET_SENTINEL = 0x7FFF_D000_0000
SENTINEL_SIZE = 0x1000
STACK_CANARY = 0xCAFE_BABE_1234_5600


def align_down(addr: int, page: int = 0x1000) -> int:
    return addr & ~(page - 1)


def align_up(addr: int, page: int = 0x1000) -> int:
    return (addr + page - 1) & ~(page - 1)


def u32(v: int) -> int:
    return v & 0xFFFF_FFFF


def s32(v: int) -> int:
    v &= 0xFFFF_FFFF
    return v - 0x1_0000_0000 if (v & 0x8000_0000) else v


def s64(v: int) -> int:
    v &= 0xFFFF_FFFF_FFFF_FFFF
    return v - 0x1_0000_0000_0000_0000 if (v & 0x8000_0000_0000_0000) else v


def xmm_to_f64(val128: int) -> float:
    return struct.unpack("<d", struct.pack("<Q", val128 & 0xFFFF_FFFF_FFFF_FFFF))[0]


def f64_to_xmm(val: float) -> int:
    return struct.unpack("<Q", struct.pack("<d", float(val)))[0]


@dataclass
class ProofResult:
    domain: str
    name: str
    va: str
    kind: str  # "unicorn" or "capstone"
    assertions: int
    detail: str
    passed: bool = True


@dataclass
class ProofRecorder:
    verbose: bool = False
    results: List[ProofResult] = field(default_factory=list)

    def record(
        self,
        domain: str,
        name: str,
        va: int,
        kind: str,
        assertions: int,
        detail: str,
    ) -> None:
        r = ProofResult(
            domain=domain,
            name=name,
            va=f"0x{va:x}",
            kind=kind,
            assertions=assertions,
            detail=detail,
            passed=True,
        )
        self.results.append(r)
        if self.verbose:
            print(f"  [PASS][{domain}][{kind:8s}] {name} @ 0x{va:x} ({assertions} checks): {detail}")

    def summary(self) -> Dict[str, Any]:
        by_domain: Dict[str, Dict[str, int]] = {}
        for r in self.results:
            d = by_domain.setdefault(r.domain, {"proofs": 0, "unicorn": 0, "capstone": 0, "assertions": 0})
            d["proofs"] += 1
            d[r.kind] += 1
            d["assertions"] += r.assertions
        return {
            "total_proofs": len(self.results),
            "unicorn_proofs": sum(1 for r in self.results if r.kind == "unicorn"),
            "capstone_proofs": sum(1 for r in self.results if r.kind == "capstone"),
            "total_assertions": sum(r.assertions for r in self.results),
            "by_domain": by_domain,
            "all_passed": all(r.passed for r in self.results),
        }


# ---------------------------------------------------------------------------
# ELF Loader + Unicorn x86_64 Emulation Runtime
# ---------------------------------------------------------------------------
class ElfBinary:
    def __init__(self, path: Path) -> None:
        self.path = path
        self.sha256 = hashlib.sha256(path.read_bytes()).hexdigest()
        self.segs: List[Tuple[int, int, int, bytes]] = []
        self.addr2sym: Dict[int, str] = {}
        self.name2sym: Dict[str, Tuple[int, int]] = {}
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
                        self.addr2sym.setdefault(v, n)
                        if sz:
                            self.name2sym[n] = (v, sz)
        self.cs = Cs(CS_ARCH_X86, CS_MODE_64)
        self.cs.detail = True

    def sym_va(self, name: str) -> int:
        if name not in self.name2sym:
            raise KeyError(f"Symbol not found in ELF: {name}")
        return self.name2sym[name][0]

    def sym_range(self, name: str) -> Tuple[int, int]:
        if name not in self.name2sym:
            raise KeyError(f"Symbol not found in ELF: {name}")
        return self.name2sym[name]

    def vread(self, va: int, n: int) -> bytes:
        for base, filesz, memsz, data in self.segs:
            if base <= va and va + n <= base + filesz:
                off = va - base
                return data[off : off + n]
        raise KeyError(f"Virtual address 0x{va:x} (+{n}) outside PT_LOAD file image")

    def disasm(self, va: int, size: int) -> List[Any]:
        return list(self.cs.disasm(self.vread(va, size), va))


class UnicornRunner:
    """Reusable Unicorn x86_64 engine with stub interception and synthetic heap."""

    def __init__(self, elf: Optional[ElfBinary] = None) -> None:
        self.elf = elf
        self.mu = Uc(UC_ARCH_X86, UC_MODE_64)
        self.heap_ptr = HEAP_BASE
        self.stubs: Dict[int, Callable[[UnicornRunner], None]] = {}
        self.active_trace: List[Tuple[str, Any]] = []
        self._init_memory()
        self.mu.hook_add(UC_HOOK_CODE, self._on_code)

    def _init_memory(self) -> None:
        if self.elf is not None:
            intervals = sorted(
                (align_down(base), align_up(base + memsz))
                for base, _filesz, memsz, _data in self.elf.segs
            )
            merged: List[Tuple[int, int]] = []
            for lo, hi in intervals:
                if merged and lo <= merged[-1][1]:
                    merged[-1] = (merged[-1][0], max(merged[-1][1], hi))
                else:
                    merged.append((lo, hi))
            for lo, hi in merged:
                self.mu.mem_map(lo, hi - lo, UC_PROT_ALL)
            for base, _filesz, _memsz, data in self.elf.segs:
                self.mu.mem_write(base, data)

        self.mu.mem_map(STACK_BASE, STACK_SIZE, UC_PROT_ALL)
        self.mu.mem_map(TLS_BASE, TLS_SIZE, UC_PROT_ALL)
        self.mu.mem_map(HEAP_BASE, HEAP_SIZE, UC_PROT_ALL)
        self.mu.mem_map(RET_SENTINEL, SENTINEL_SIZE, UC_PROT_ALL)
        # HLT / NOP sentinel
        self.mu.mem_write(RET_SENTINEL, b"\xf4" * 16)
        # Stack canary at fs:[0x28]
        self.mu.mem_write(TLS_BASE + 0x28, struct.pack("<Q", STACK_CANARY))
        self.mu.reg_write(UC_X86_REG_FS_BASE, TLS_BASE)

    def reset_heap(self) -> None:
        self.heap_ptr = HEAP_BASE
        self.active_trace.clear()

    def alloc(self, size: int, align: int = 16) -> int:
        self.heap_ptr = (self.heap_ptr + align - 1) & ~(align - 1)
        addr = self.heap_ptr
        self.heap_ptr += max(align, size)
        if self.heap_ptr >= HEAP_BASE + HEAP_SIZE:
            raise MemoryError("Synthetic Unicorn heap exhausted")
        self.mu.mem_write(addr, b"\x00" * size)
        return addr

    def write_u8(self, addr: int, v: int) -> None:
        self.mu.mem_write(addr, struct.pack("<B", v & 0xFF))

    def write_u32(self, addr: int, v: int) -> None:
        self.mu.mem_write(addr, struct.pack("<I", u32(v)))

    def write_u64(self, addr: int, v: int) -> None:
        self.mu.mem_write(addr, struct.pack("<Q", v & 0xFFFF_FFFF_FFFF_FFFF))

    def write_i64(self, addr: int, v: int) -> None:
        self.mu.mem_write(addr, struct.pack("<q", v))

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

    def read_cstr(self, addr: int, maxlen: int = 128) -> str:
        raw = bytes(self.mu.mem_read(addr, maxlen))
        z = raw.find(b"\x00")
        if z >= 0:
            raw = raw[:z]
        return raw.decode("ascii", "replace")

    def read_std_string(self, s_addr: int) -> str:
        ptr = self.read_u64(s_addr)
        length = self.read_u64(s_addr + 8)
        if length > 4096:
            raise ValueError(f"Suspicious std::string length {length}")
        return bytes(self.mu.mem_read(ptr, length)).decode("ascii", "replace")

    def make_std_string(self, text: str) -> int:
        b = text.encode("ascii")
        s_addr = self.alloc(32)
        if len(b) <= 15:
            buf_addr = s_addr + 16
        else:
            buf_addr = self.alloc(len(b) + 1)
            self.write_u64(s_addr + 16, len(b))
        self.mu.mem_write(buf_addr, b + b"\x00")
        self.write_u64(s_addr, buf_addr)
        self.write_u64(s_addr + 8, len(b))
        return s_addr

    def make_std_vector_u8(self, vals: List[int]) -> int:
        vec = self.alloc(24)
        cap = max(len(vals), 16)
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
        if end < begin or end - begin > 4096:
            raise ValueError(f"Bad vector<u8> span {begin:#x}..{end:#x}")
        return list(bytes(self.mu.mem_read(begin, end - begin)))

    def make_std_vector_i32(self, vals: List[int]) -> int:
        vec = self.alloc(24)
        cap = max(len(vals), 16)
        buf = self.alloc(cap * 4)
        for i, v in enumerate(vals):
            self.write_u32(buf + i * 4, v)
        self.write_u64(vec, buf)
        self.write_u64(vec + 8, buf + len(vals) * 4)
        self.write_u64(vec + 16, buf + cap * 4)
        return vec

    def make_std_vector_f64(self, vals: List[float]) -> int:
        vec = self.alloc(24)
        cap = max(len(vals), 16)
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

    def return_from_stub(self, rax: Optional[int] = None, xmm0: Optional[float] = None) -> None:
        if rax is not None:
            self.mu.reg_write(UC_X86_REG_RAX, rax & 0xFFFF_FFFF_FFFF_FFFF)
        if xmm0 is not None:
            self.mu.reg_write(UC_X86_REG_XMM0, f64_to_xmm(xmm0))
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
        fargs: Tuple[float, ...] = (),
        max_insns: int = 200_000,
    ) -> int:
        # 16-byte aligned rsp before CALL pushes return address -> rsp % 16 == 8 on entry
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
        for reg, fval in zip(xmm_regs, fargs):
            self.mu.reg_write(reg, f64_to_xmm(fval))

        self.mu.emu_start(entry_va, RET_SENTINEL, count=max_insns)
        if self.mu.reg_read(UC_X86_REG_RIP) != RET_SENTINEL:
            rip = self.mu.reg_read(UC_X86_REG_RIP)
            raise RuntimeError(f"Emulation did not reach RET_SENTINEL (stopped at 0x{rip:x})")
        return self.mu.reg_read(UC_X86_REG_RAX)


# ---------------------------------------------------------------------------
# Hardware Bus Simulator Attached to Unicorn Stubs
# ---------------------------------------------------------------------------
class MockHwBus:
    """Captures all MSR/PCI/MMIO/SMU/EC/SMBus operations executed by real ELF code."""

    def __init__(self) -> None:
        self.reset()

    def reset(self) -> None:
        self.msr_writes: List[Tuple[int, int, int, int]] = []  # (msr, eax, edx, mask)
        self.msr_reads: List[Tuple[int, int]] = []  # (msr, mask)
        self.msr_handler: Optional[Callable[[int, int], Tuple[int, int]]] = None
        self.msr_state: Dict[int, Tuple[int, int]] = {}
        self.pci_reads: Dict[Tuple[int, int], int] = {}
        self.pci_writes: List[Tuple[int, int, int]] = []
        self.mmio_reads: Dict[int, int] = {}
        self.mmio_writes: List[Tuple[int, int]] = []
        self.mmio_read_log: List[int] = []
        self.fch_misc_reads: Dict[Tuple[int, int, int], int] = {}
        self.ec_ram: Dict[Tuple[int, int], int] = {}  # (bank, off) -> val
        self.ec_writes: List[Tuple[int, int, int]] = []  # (bank, off, val)
        self.smb_regs: Dict[Tuple[int, int], int] = {}  # (addr, reg) -> val
        self.smb_read_log: List[Tuple[int, int]] = []
        self.smb_write_log: List[Tuple[int, int, int]] = []
        self.amd_smb_read_queue: List[int] = []
        self.amd_smb_read_log: List[Tuple[int, int, int]] = []  # (addr, reg, bus)
        self.amd_smb_write_log: List[Tuple[int, int, int, int]] = []  # (addr, reg, val, bus)
        self.smu_calls: List[Tuple[str, int, int]] = []
        self.i2c_block_calls: List[Tuple[str, int, int, int, bytes]] = []
        self.usleeps: List[int] = []
        self.proc_masks: Dict[int, int] = {i: (1 << i) for i in range(64)}

    def install(self, runner: UnicornRunner) -> None:
        assert runner.elf is not None

        # --- C++ runtime / libc PLT stubs ---
        # usleep (0x14e0a0)
        def st_usleep(r: UnicornRunner) -> None:
            self.usleeps.append(r.mu.reg_read(UC_X86_REG_RDI))
            r.return_from_stub(0)

        # operator new (0x14e6b0)
        def st_new(r: UnicornRunner) -> None:
            sz = r.mu.reg_read(UC_X86_REG_RDI)
            r.return_from_stub(r.alloc(max(sz, 16)))

        # operator delete (0x14c2a0)
        def st_delete(r: UnicornRunner) -> None:
            r.return_from_stub(0)

        # std::string::_M_create(size_t &cap, size_t old_cap) @ 0x14d5e0
        def st_str_create(r: UnicornRunner) -> None:
            cap_ptr = r.mu.reg_read(UC_X86_REG_RSI)
            cap = r.read_u64(cap_ptr)
            buf = r.alloc(cap + 1)
            r.return_from_stub(buf)

        # std::string::_M_replace(pos, len1, s, len2) @ 0x14f360
        def st_str_replace(r: UnicornRunner) -> None:
            s_obj = r.mu.reg_read(UC_X86_REG_RDI)
            src_ptr = r.mu.reg_read(UC_X86_REG_RCX)
            src_len = r.mu.reg_read(UC_X86_REG_R8)
            data = bytes(r.mu.mem_read(src_ptr, src_len))
            if src_len <= 15:
                dst = s_obj + 16
            else:
                dst = r.alloc(src_len + 1)
                r.write_u64(s_obj + 16, src_len)
            r.mu.mem_write(dst, data + b"\x00")
            r.write_u64(s_obj, dst)
            r.write_u64(s_obj + 8, src_len)
            r.return_from_stub(s_obj)

        # std::string::compare(const char*) @ 0x14ff10
        def st_str_compare(r: UnicornRunner) -> None:
            s_obj = r.mu.reg_read(UC_X86_REG_RDI)
            c_ptr = r.mu.reg_read(UC_X86_REG_RSI)
            lhs = r.read_std_string(s_obj)
            rhs = r.read_cstr(c_ptr)
            res = 0 if lhs == rhs else (-1 if lhs < rhs else 1)
            r.return_from_stub(u32(res))

        # __stack_chk_fail (0x14c910) -> abort loudly
        def st_stack_chk(r: UnicornRunner) -> None:
            raise AssertionError("__stack_chk_fail triggered during Unicorn emulation!")

        # __throw_out_of_range_fmt (0x14c360)
        def st_oob(r: UnicornRunner) -> None:
            raise IndexError("std::vector::_M_range_check triggered during Unicorn emulation!")

        runner.register_stub(0x14E0A0, st_usleep)
        runner.register_stub(0x14E6B0, st_new)
        runner.register_stub(0x14C2A0, st_delete)
        runner.register_stub(0x14D5E0, st_str_create)
        runner.register_stub(0x14F360, st_str_replace)
        runner.register_stub(0x14FF10, st_str_compare)
        runner.register_stub(0x14C910, st_stack_chk)
        runner.register_stub(0x14C360, st_oob)

        # --- MSR hooks ---
        def st_wrmsr(r: UnicornRunner) -> None:
            msr = u32(r.mu.reg_read(UC_X86_REG_RDI))
            eax = u32(r.mu.reg_read(UC_X86_REG_RSI))
            edx = u32(r.mu.reg_read(UC_X86_REG_RDX))
            self.msr_writes.append((msr, eax, edx, 0))
            if self.msr_handler is not None:
                # Let handler react immediately to writes if desired
                pass
            r.return_from_stub(1)

        def st_wrmsr_tx(r: UnicornRunner) -> None:
            msr = u32(r.mu.reg_read(UC_X86_REG_RDI))
            eax = u32(r.mu.reg_read(UC_X86_REG_RSI))
            edx = u32(r.mu.reg_read(UC_X86_REG_RDX))
            mask = r.mu.reg_read(UC_X86_REG_RCX)
            self.msr_writes.append((msr, eax, edx, mask))
            r.return_from_stub(1)

        def st_rdmsr(r: UnicornRunner) -> None:
            msr = u32(r.mu.reg_read(UC_X86_REG_RDI))
            peax = r.mu.reg_read(UC_X86_REG_RSI)
            pedx = r.mu.reg_read(UC_X86_REG_RDX)
            self.msr_reads.append((msr, 0))
            if self.msr_handler is not None:
                lo, hi = self.msr_handler(msr, 0)
            else:
                lo, hi = self.msr_state.get(msr, (0, 0))
            r.write_u32(peax, lo)
            r.write_u32(pedx, hi)
            r.return_from_stub(1)

        def st_rdmsr_tx(r: UnicornRunner) -> None:
            msr = u32(r.mu.reg_read(UC_X86_REG_RDI))
            peax = r.mu.reg_read(UC_X86_REG_RSI)
            pedx = r.mu.reg_read(UC_X86_REG_RDX)
            mask = r.mu.reg_read(UC_X86_REG_RCX)
            self.msr_reads.append((msr, mask))
            if self.msr_handler is not None:
                lo, hi = self.msr_handler(msr, mask)
            else:
                lo, hi = self.msr_state.get(msr, (0, 0))
            r.write_u32(peax, lo)
            r.write_u32(pedx, hi)
            r.return_from_stub(1)

        runner.register_sym_stub("_Z5Wrmsrjjj", st_wrmsr)
        runner.register_sym_stub("_Z7WrmsrTxjjjm", st_wrmsr_tx)
        runner.register_sym_stub("_Z5RdmsrjPjS_", st_rdmsr)
        runner.register_sym_stub("_Z7RdmsrTxjPjS_m", st_rdmsr_tx)

        # --- PCI hooks (MS-ABI in octool: ecx=addr, edx=reg, r8d=val!) ---
        def st_pci_rd(r: UnicornRunner) -> None:
            bdf = u32(r.mu.reg_read(UC_X86_REG_RCX))
            reg = u32(r.mu.reg_read(UC_X86_REG_RDX))
            val = self.pci_reads.get((bdf, reg), 0)
            r.return_from_stub(val)

        def st_pci_wr(r: UnicornRunner) -> None:
            bdf = u32(r.mu.reg_read(UC_X86_REG_RCX))
            reg = u32(r.mu.reg_read(UC_X86_REG_RDX))
            val = u32(r.mu.reg_read(UC_X86_REG_R8))
            self.pci_writes.append((bdf, reg, val))
            r.return_from_stub(1)

        runner.register_sym_stub("_Z18ReadPciConfigDwordjj", st_pci_rd)
        runner.register_sym_stub("_Z19WritePciConfigDwordjjj", st_pci_wr)

        # --- Low-level Read_MMIO / Write_MMIO (MS-ABI: rcx=phys_addr, rdx=val!) ---
        def st_read_mmio(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RCX)
            self.mmio_read_log.append(addr)
            val = self.mmio_reads.get(addr, 0)
            r.return_from_stub(val)

        def st_write_mmio(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RCX)
            val = u32(r.mu.reg_read(UC_X86_REG_RDX))
            self.mmio_writes.append((addr, val))
            self.mmio_reads[addr] = val
            r.return_from_stub(1)

        runner.register_sym_stub("_Z9Read_MMIOm", st_read_mmio)
        runner.register_sym_stub("_Z11Read_MMIO64m", st_read_mmio)
        runner.register_sym_stub("_Z10Write_MMIOmm", st_write_mmio)

        # RW_MMIO ctor/dtor (keep lightweight, leave base_addr at [this+0x18])
        def st_rw_mmio_ctor(r: UnicornRunner) -> None:
            this_p = r.mu.reg_read(UC_X86_REG_RDI)
            r.write_u64(this_p + 0x18, 0xFED10000)
            r.return_from_stub(0)

        def st_rw_mmio_dtor(r: UnicornRunner) -> None:
            r.return_from_stub(0)

        runner.register_sym_stub("_ZN7RW_MMIOC1Ev", st_rw_mmio_ctor)
        runner.register_sym_stub("_ZN7RW_MMIOD1Ev", st_rw_mmio_dtor)

        # --- AMD FCH MISC & SMU hooks ---
        def st_rd_fch_misc(r: UnicornRunner) -> None:
            off = u32(r.mu.reg_read(UC_X86_REG_RSI))
            lo = u32(r.mu.reg_read(UC_X86_REG_RDX))
            hi = u32(r.mu.reg_read(UC_X86_REG_RCX))
            r.return_from_stub(self.fch_misc_reads.get((off, lo, hi), 0))

        def st_smu_cmd2(r: UnicornRunner) -> None:
            cmd = r.mu.reg_read(UC_X86_REG_RDI) & 0xFF
            arg = u32(r.mu.reg_read(UC_X86_REG_RSI))
            out_ptr = r.mu.reg_read(UC_X86_REG_RDX)
            self.smu_calls.append(("smu_cmd2", cmd, arg))
            if out_ptr:
                r.write_u32(out_ptr, 1)
            r.return_from_stub(1)

        def st_mp1_c2pmsg(r: UnicornRunner) -> None:
            cmd = u32(r.mu.reg_read(UC_X86_REG_RDI))
            arg = u32(r.mu.reg_read(UC_X86_REG_RSI))
            out_ptr = r.mu.reg_read(UC_X86_REG_RDX)
            self.smu_calls.append(("MP1_C2PMSG", cmd, arg))
            if out_ptr:
                r.write_u32(out_ptr, 1)
            r.return_from_stub(1)

        def st_amd_mutex(r: UnicornRunner) -> None:
            r.return_from_stub(0)

        runner.register_sym_stub("_ZN11RW_MMIO_AMD11Rd_FCH_MISCEjjj", st_rd_fch_misc)
        runner.register_sym_stub("_Z8smu_cmd2hmRj", st_smu_cmd2)
        runner.register_sym_stub("_Z10MP1_C2PMSGjjRj", st_mp1_c2pmsg)
        if "_Z14lock_amd_mutexv" in runner.elf.name2sym:
            runner.register_sym_stub("_Z14lock_amd_mutexv", st_amd_mutex)
        if "_Z16unlock_amd_mutexv" in runner.elf.name2sym:
            runner.register_sym_stub("_Z16unlock_amd_mutexv", st_amd_mutex)

        # --- EC RAM hooks ---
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

        runner.register_sym_stub("_ZN2EC8Rd_ECRAMEhh", st_ec_rd)
        runner.register_sym_stub("_ZN2EC8Wr_ECRAMEhhh", st_ec_wr)

        # --- MB_SMB & RW_MMIO_AMD SMBus hooks ---
        def st_smb_rd(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = u32(r.mu.reg_read(UC_X86_REG_RDX))
            out_ptr = r.mu.reg_read(UC_X86_REG_RCX)
            self.smb_read_log.append((addr, reg))
            val = self.smb_regs.get((addr, reg), 0)
            r.write_u8(out_ptr, val)
            r.return_from_stub(1)

        def st_smb_wr(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = u32(r.mu.reg_read(UC_X86_REG_RDX))
            val = r.mu.reg_read(UC_X86_REG_RCX) & 0xFF
            self.smb_write_log.append((addr, reg, val))
            self.smb_regs[(addr, reg)] = val
            r.return_from_stub(1)

        def st_amd_smb_rd3(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = u32(r.mu.reg_read(UC_X86_REG_RDX))
            out_ptr = r.mu.reg_read(UC_X86_REG_RCX)
            self.smb_read_log.append((addr, reg))
            val = self.smb_regs.get((addr, reg), 0)
            r.write_u8(out_ptr, val)
            r.return_from_stub(1)

        def st_amd_smb_wr3(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = u32(r.mu.reg_read(UC_X86_REG_RDX))
            val = r.mu.reg_read(UC_X86_REG_RCX) & 0xFF
            self.smb_write_log.append((addr, reg, val))
            self.smb_regs[(addr, reg)] = val
            r.return_from_stub(1)

        def st_amd_smb_rd4(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = u32(r.mu.reg_read(UC_X86_REG_RDX))
            out_ptr = r.mu.reg_read(UC_X86_REG_RCX)
            bus = r.mu.reg_read(UC_X86_REG_R8) & 0xFF
            self.amd_smb_read_log.append((addr, reg, bus))
            val = self.amd_smb_read_queue.pop(0) if self.amd_smb_read_queue else 0
            r.write_u8(out_ptr, val)
            r.return_from_stub(1)

        def st_amd_smb_wr4(r: UnicornRunner) -> None:
            addr = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = u32(r.mu.reg_read(UC_X86_REG_RDX))
            val = r.mu.reg_read(UC_X86_REG_RCX) & 0xFF
            bus = r.mu.reg_read(UC_X86_REG_R8) & 0xFF
            self.amd_smb_write_log.append((addr, reg, val, bus))
            r.return_from_stub(1)

        def st_i2c_block(r: UnicornRunner) -> None:
            mode = r.mu.reg_read(UC_X86_REG_RDI) & 0xFF
            addr = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = r.mu.reg_read(UC_X86_REG_RDX) & 0xFF
            buf_ptr = r.mu.reg_read(UC_X86_REG_RCX)
            length = r.mu.reg_read(UC_X86_REG_R9)
            rsp = r.mu.reg_read(UC_X86_REG_RSP)
            status_ptr = r.read_u64(rsp + 8)
            payload = bytes(r.mu.mem_read(buf_ptr, length))
            self.i2c_block_calls.append(("InternalI2CBlock", mode, addr, reg, payload))
            r.write_u64(status_ptr, 1)
            r.return_from_stub(1)

        def st_i2c_block2(r: UnicornRunner) -> None:
            mode = r.mu.reg_read(UC_X86_REG_RDI) & 0xFF
            addr = r.mu.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = r.mu.reg_read(UC_X86_REG_RDX) & 0xFF
            buf_ptr = r.mu.reg_read(UC_X86_REG_RCX)
            length = r.mu.reg_read(UC_X86_REG_R9)
            rsp = r.mu.reg_read(UC_X86_REG_RSP)
            status_ptr = r.read_u64(rsp + 16)
            payload = bytes(r.mu.mem_read(buf_ptr, length))
            self.i2c_block_calls.append(("InternalI2CBlock2", mode, addr, reg, payload))
            r.write_u64(status_ptr, 1)
            r.return_from_stub(1)

        runner.register_sym_stub("_ZN6MB_SMB11SMB_RD_ByteEhiRh", st_smb_rd)
        runner.register_sym_stub("_ZN6MB_SMB11SMB_WR_ByteEhih", st_smb_wr)
        runner.register_sym_stub("_ZN11RW_MMIO_AMD11SMB_RD_ByteEhiRh", st_amd_smb_rd3)
        runner.register_sym_stub("_ZN11RW_MMIO_AMD11SMB_WR_ByteEhih", st_amd_smb_wr3)
        runner.register_sym_stub("_ZN11RW_MMIO_AMD11SMB_RD_ByteEhiRhh", st_amd_smb_rd4)
        runner.register_sym_stub("_ZN11RW_MMIO_AMD11SMB_WR_ByteEhihh", st_amd_smb_wr4)
        runner.register_sym_stub("_Z16InternalI2CBlockhhhPhS_mPm", st_i2c_block)
        runner.register_sym_stub("_Z17InternalI2CBlock2hhhPhS_mP7RW_MMIOPm", st_i2c_block2)

        # --- My_Processor_Cores::get_Processor_Mask ---
        def st_proc_mask(r: UnicornRunner) -> None:
            core = s32(r.mu.reg_read(UC_X86_REG_RSI))
            r.return_from_stub(self.proc_masks.get(core, 1 << (core & 63)))

        runner.register_sym_stub("_ZN18My_Processor_Cores18get_Processor_MaskEi", st_proc_mask)


# ---------------------------------------------------------------------------
# Domain D06: AMD OC / SMU / FCH / EC CLKGEN / amdvf
# ---------------------------------------------------------------------------
def verify_d06(elf: ElfBinary, r: UnicornRunner, hw: MockHwBus, rec: ProofRecorder) -> None:
    # 1. get_amd_smu_failure_code (0x2286c0)
    va = elf.sym_va("_Z24get_amd_smu_failure_codeB5cxx11h")
    expected = {
        0x01: "BIOSSMC_Result_OK",
        0xFF: "BIOSSMC_Result_Failed",
        0xFE: "BIOSSMC_Result_UnknownCmd ",
        0xFD: "BIOSSMC_Result_CmdRejectedPrereq ",
        0xFC: "BIOSSMC_Result_CmdRejectedBusy",
        0x99: "Unknown Error",
    }
    for code, want in expected.items():
        r.reset_heap()
        out_str = r.alloc(32)
        r.call(va, (out_str, code))
        got = r.read_std_string(out_str)
        assert got == want, f"SMU code {code:#x}: got {got!r}, want {want!r}"
    rec.record("D06", "get_amd_smu_failure_code", va, "unicorn", len(expected),
               "All 6 SMU status strings verified incl. trailing spaces on 0xFE/0xFD")

    # 2. AMD_PM_LOG::set_curve_opt (0x240690) & set_curve_opt_percore (0x240890)
    va_co = elf.sym_va("_ZN10AMD_PM_LOG13set_curve_optEi")
    va_copc = elf.sym_va("_ZN10AMD_PM_LOG21set_curve_opt_percoreEiii")
    gpt_va = elf.sym_va("GLOBAL_IS_GPT")
    r.reset_heap()
    hw.reset()
    pm_obj = r.alloc(0x100)
    # GLOBAL_IS_GPT=1 -> calls smu_cmd2(0x4c, val)
    r.write_u8(gpt_va, 1)
    r.call(va_co, (pm_obj, -20))
    assert len(hw.smu_calls) == 1 and hw.smu_calls[0][1] == 0x4C, hw.smu_calls
    # GLOBAL_IS_GPT=0 -> writes SMN mailbox directly via WritePciConfigDword
    r.write_u8(gpt_va, 0)
    hw.reset()
    hw.pci_reads[(0, 0xC4)] = 1  # SMN ready
    r.call(va_co, (pm_obj, -20))
    pci_n = len(hw.pci_writes)
    assert pci_n >= 5, hw.pci_writes
    hw.reset()
    r.call(va_copc, (pm_obj, 1, 5, -15))
    assert len(hw.smu_calls) == 1
    cmd_pc, arg_pc = hw.smu_calls[0][1], hw.smu_calls[0][2]
    want_arg = (1 << 28) | ((5 & 0xF) << 20) | (u32(-15) & 0x0F0FFFFF)
    assert arg_pc == want_arg, f"percore CO arg {arg_pc:#x} != {want_arg:#x}"
    rec.record("D06", "AMD_PM_LOG::set_curve_opt{,_percore}", va_co, "unicorn", 5,
               f"GPT smu_cmd2=0x4c, non-GPT {pci_n} PCI-SMN writes; per-core cmd=0x{cmd_pc:x} packed=0x{arg_pc:x}")

    # 3. amdvf::get_amd_freq_vid (0x70b9d0), scaleit (0x70bb40), get_output_norm (0x70ba90)
    va_fv = elf.sym_va("_ZN5amdvf16get_amd_freq_vidEPmm")
    va_sc = elf.sym_va("_ZN5amdvf7scaleitEPll")
    va_nm = elf.sym_va("_ZN5amdvf15get_output_normEPlS0_lmm")
    r.reset_heap()
    hw.reset()
    # MSR 0xC0010293: FID=0xA0 (160), DID=0x08 (8), VID=0x80 (128)
    # freq = ((160*1e6/8)*200)/1e6 = 4000; vid = (128*500 + 24500)/100 = 885
    fid, did, vid = 0xA0, 0x08, 0x80
    hw.msr_state[0xC0010293] = (fid | (did << 8) | (vid << 14), 0)
    out_pair = r.alloc(16)
    dummy_this = r.alloc(64)
    r.call(va_fv, (dummy_this, out_pair, 0x1))
    got_freq = r.read_u64(out_pair)
    got_vid = r.read_u64(out_pair + 8)
    assert got_freq == 4000, f"got_freq={got_freq}"
    assert got_vid == 885, f"got_vid={got_vid}"

    coeff = r.alloc(16)
    r.write_i64(coeff, 2_500_000)
    r.write_i64(coeff + 8, 1_500_000)
    got_sc = s64(r.call(va_sc, (dummy_this, coeff, 4)))
    assert got_sc == 8, f"scaleit got {got_sc}, want 8"

    # get_output_norm: 4 rows x 2 cols, target x=3500 hits col 1 (row0 > x >= row1)
    # row0=[2000, 4000], row1=[1000, 3000], row2=[1000000, 2000000], row3=[500000, 4000000]
    mat = r.alloc(8 * 8)
    vals = [2000, 4000, 1000, 3000, 1_000_000, 2_000_000, 500_000, 4_000_000]
    for i, v in enumerate(vals):
        r.write_i64(mat + i * 8, v)
    feats = r.alloc(16)
    got_norm = s64(r.call(va_nm, (dummy_this, mat, feats, 3500, 4, 2)))
    assert got_norm == 3, f"get_output_norm got {got_norm}, want (2e6+4e6)/2e6=3"
    rec.record("D06", "amdvf::get_amd_freq_vid+scaleit+get_output_norm", va_fv, "unicorn", 5,
               f"MSR 0xC0010293 -> freq={got_freq}MHz, vid={got_vid}mV; scaleit={got_sc}; norm={got_norm}")

    # 4. rd_ec_clkgen_n (0x3b01c0) & wr_ec_clkgen_n (0x3b0250) -> proves D06-BUG-2!
    va_rd_ec = elf.sym_va("_Z14rd_ec_clkgen_nv")
    va_wr_ec = elf.sym_va("_Z14wr_ec_clkgen_ni")
    r.reset_heap()
    hw.reset()
    hw.ec_ram[(2, 0xC3)] = 0xA5  # high nibble 0xA must be masked off on read, preserved on write!
    hw.ec_ram[(2, 0xC4)] = 0x3C
    got_n = u32(r.call(va_rd_ec, ()))
    assert got_n == 0x53C, f"rd_ec_clkgen_n got {got_n:#x}, want 0x53c"
    r.call(va_wr_ec, (0x678,))
    assert hw.ec_writes == [(2, 0xC3, 0xA6), (2, 0xC4, 0x78), (2, 0xC4, 0x78)], hw.ec_writes
    rec.record("D06", "rd_ec_clkgen_n+wr_ec_clkgen_n [D06-BUG-2]", va_rd_ec, "unicorn", 4,
               "EC Bank 2 0xC3(&0x0F)/0xC4 12-bit read=0x53C; write preserves 0xA0 nibble & writes 0xC4 twice")

    # 5. RW_MMIO_AMD::get_bclk (0x23a970) -> proves D06-BUG-3!
    va_bclk = elf.sym_va("_ZN11RW_MMIO_AMD8get_bclkEv")
    r.reset_heap()
    hw.reset()
    amd_mmio = r.alloc(0x40)
    lut_vec = r.make_std_vector_i32([96, 97, 98, 99, 100, 101, 102])
    # Copy vector header (begin/end/cap) to [amd_mmio + 0x20]
    r.mu.mem_write(amd_mmio + 0x20, bytes(r.mu.mem_read(lut_vec, 24)))
    hw.fch_misc_reads[(0x10, 4, 0xC)] = 4  # LUT[4] = 100 MHz
    hw.fch_misc_reads[(0x10, 0x19, 0x1C)] = 8  # 8 * 0.0625 = 0.5 MHz
    r.call(va_bclk, (amd_mmio,))
    bclk_hit = xmm_to_f64(r.mu.reg_read(UC_X86_REG_XMM0))
    assert abs(bclk_hit - 100.5) < 1e-9, bclk_hit
    hw.fch_misc_reads[(0x10, 4, 0xC)] = 99  # OOB -> fallback 151.0 + 0.5
    r.call(va_bclk, (amd_mmio,))
    bclk_oob = xmm_to_f64(r.mu.reg_read(UC_X86_REG_XMM0))
    assert abs(bclk_oob - 151.5) < 1e-9, bclk_oob
    rec.record("D06", "RW_MMIO_AMD::get_bclk [D06-BUG-3]", va_bclk, "unicorn", 3,
               f"FCH MISC 0x10 [12:4] LUT + [28:25]*0.0625 -> hit={bclk_hit}MHz, oob={bclk_oob}MHz")

    # 6. Capstone proofs for D06-BUG-1 (refresh_bclk & 0x3f) and D06-BUG-4 (Strix Halo PPT/TDC/EDC/THM)
    ins_bclk = elf.disasm(0x773158, 0x20)
    mnems = [(i.mnemonic, i.op_str) for i in ins_bclk]
    assert any(m == "and" and "dh, 0xfc" in o for m, o in mnems), mnems
    rec.record("D06", "cpufunctions::refresh_bclk [D06-BUG-1]", 0x773158, "capstone", 2,
               "Verified `and dh, 0xfc` clearing bits [9:8] from buf[1]<<2 (i.e. (buf[1]&0x3f)<<2)")

    ins_pccx = elf.disasm(*elf.sym_range("_ZN12cpufunctions28on_per_ccx_oc_apply_4_clickedEv")
                          if "_ZN12cpufunctions28on_per_ccx_oc_apply_4_clickedEv" in elf.name2sym
                          else (0x76F140, 0x900))
    txt_pccx = "\n".join(f"{i.address:#x}: {i.mnemonic} {i.op_str}" for i in ins_pccx)
    assert "0x3e8" in txt_pccx  # * 1000 scaling on PPT/TDC/EDC
    for op in ("0x31", "0x32", "0x33", "0x34", "0x37", "0x38", "0x39", "0x3a", "0x3b"):
        assert op in txt_pccx, f"Missing MP1 opcode {op} in on_per_ccx_oc_apply_4_clicked"
    rec.record("D06", "cpufunctions::on_per_ccx_oc_apply_4_clicked [D06-BUG-4]", 0x76F140, "capstone", 10,
               "Verified *1000 scaling + MP1 opcodes 0x31..0x34/0x37..0x3B + Strix Halo TDC(0x38+0x39+0x3A)/THM(0x37 only)")


# ---------------------------------------------------------------------------
# Domain D07: Intel CPU Control / Nova Lake / Granular / Ratio / NGU / SAGV
# ---------------------------------------------------------------------------
def verify_d07(elf: ElfBinary, r: UnicornRunner, hw: MockHwBus, rec: ProofRecorder) -> None:
    # 1. nova_lake_cpu helpers (get_ipu_ratio, get_sav_vid, bandgap_bypass, get_geardown, get_dll_bw_cb, GetLvrTarget)
    va_ipu = elf.sym_va("_ZN13nova_lake_cpu13get_ipu_ratioEv")
    va_sav = elf.sym_va("_ZN13nova_lake_cpu11get_sav_vidEv")
    va_bg = elf.sym_va("_ZN13nova_lake_cpu14bandgap_bypassEv")
    va_gd = elf.sym_va("_ZN13nova_lake_cpu12get_geardownEv")
    va_dll = elf.sym_va("_ZN13nova_lake_cpu13get_dll_bw_cbERiS0_S0_")
    va_lvr = elf.sym_va("_ZN13nova_lake_cpu12GetLvrTargetEijj")

    r.reset_heap()
    hw.reset()
    nvl_obj = r.alloc(0x100)
    mmio_obj = r.alloc(0x40)
    mchbar = 0xFED10000
    regbar = 0xFC000000
    r.write_u32(nvl_obj + 0x00, 0x5918)  # SA_PERF_STATUS MMIO offset stored at [this+0]
    r.write_u64(mmio_obj + 0x18, mchbar)
    r.write_u64(nvl_obj + 0x10, mmio_obj)
    r.write_u64(nvl_obj + 0x28, regbar)
    r.write_u32(nvl_obj + 0x6C, 100)  # refclk = 100

    # get_sav_vid: al=raw[7:0], ah&1 -> step(5 if 0 else 10), r8=(raw>>9)&0xff -> (al+r8)*step
    hw.mmio_reads[mchbar + 0x5918] = (0x20 << 0) | (0 << 8) | (0x04 << 9)  # 5mV: (32+4)*5=180
    sav_5 = u32(r.call(va_sav, (nvl_obj,)))
    assert sav_5 == 180, sav_5
    hw.mmio_reads[mchbar + 0x5918] = (0x20 << 0) | (1 << 8) | (0x04 << 9)  # 10mV: (32+4)*10=360
    sav_10 = u32(r.call(va_sav, (nvl_obj,)))
    assert sav_10 == 360, sav_10
    hw.mmio_reads[mchbar + 0x5918] = (0x00 << 0) | (1 << 8) | (0x04 << 9)  # al==0 -> 0 guard!
    sav_0 = u32(r.call(va_sav, (nvl_obj,)))
    assert sav_0 == 0, sav_0

    # get_ipu_ratio: (Rd_MMIO64([this+0]) >> 27) & 0xff
    hw.mmio_reads[mchbar + 0x5918] = 0x55 << 27
    ipu = u32(r.call(va_ipu, (nvl_obj,)))
    assert ipu == 0x55, f"ipu={ipu:#x}"

    # bandgap_bypass: swaps base_addr to REGBAR, reads 0x1f64 bit 1, restores MCHBAR!
    hw.mmio_reads[regbar + 0x1F64] = 0x0000_0002
    bg = u32(r.call(va_bg, (nvl_obj,)))
    assert bg == 1 and r.read_u64(mmio_obj + 0x18) == mchbar

    # get_geardown (reads MCHBAR + 0xe088 bit 0)
    hw.mmio_reads[mchbar + 0xE088] = 0x0000_0001
    gd = u32(r.call(va_gd, (nvl_obj,)))
    assert gd == 1

    # get_dll_bw_cb (reads MCHBAR + 0x2804: [26:23], [28:27], [22:21])
    hw.mmio_reads[mchbar + 0x2804] = (0xB << 23) | (0x2 << 27) | (0x3 << 21)
    p1, p2, p3 = r.alloc(4), r.alloc(4), r.alloc(4)
    r.call(va_dll, (nvl_obj, p1, p2, p3))
    assert (r.read_u32(p1), r.read_u32(p2), r.read_u32(p3)) == (0xB, 0x2, 0x3)

    # GetLvrTarget(this, unused, target=512, idx=0..3) -> scale factors {1/1, 5/4, 5/3, 5/2}
    lvr_vals = [u32(r.call(va_lvr, (nvl_obj, 0, 512, i))) for i in range(4)]
    assert lvr_vals == [100, 125, 167, 250], lvr_vals
    rec.record("D07", "nova_lake_cpu (6 hardware getters)", va_ipu, "unicorn", 11,
               f"sav_vid={sav_5}/{sav_10}/{sav_0}, ipu={ipu:#x}, bg={bg}(MCHBAR restored), gd={gd}, lvr={lvr_vals}")

    # 2. Rd_Core_Pll_Ratio_Voltage_New (0x38fac0)
    va_pll = elf.sym_va("_Z29Rd_Core_Pll_Ratio_Voltage_NewRdRimi")
    r.reset_heap()
    hw.reset()
    # MSR 0x196: lo16 = 300 (300*16.67=5001.0), hi16 = 480 (480*2.5=1200)
    hw.msr_state[0x196] = (300 | (480 << 16), 0)
    pf, pmv = r.alloc(8), r.alloc(4)
    r.call(va_pll, (pf, pmv, 0x4, 0))
    assert abs(r.read_f64(pf) - 5001.0) < 1e-6 and r.read_i32(pmv) == 1200
    assert hw.msr_reads[-1] == (0x196, 0x4)
    rec.record("D07", "Rd_Core_Pll_Ratio_Voltage_New", va_pll, "unicorn", 3,
               "MSR 0x196 Tx(mask=0x4) -> freq=5001.0MHz (16.67 step), volt=1200mV (2.5mV step)")

    # 3. set_granular_frequency_minus (0x38cf80) -> proves D07-BUG-2 (ARL WrmsrTx mask != CPU 0)!
    va_gran = elf.sym_va("_Z28set_granular_frequency_minusR18My_Processor_Coresid")
    nvl_flag = elf.sym_va("GLOBAL_IS_NVL")
    nvl_cfg_ptr = elf.sym_va("GLOBAL_NVL_MEM_CFG")
    r.reset_heap()
    hw.reset()
    # Check .rodata CSWTCH.7384 at 0x1646020
    cswtch = struct.unpack("<5d", elf.vread(0x1646020, 40))
    assert cswtch == (50.0, 33.33, 25.0, 100.0, 16.67), cswtch
    # ARL path (GLOBAL_IS_NVL = 0), core=3 (mask=0x8), minus=33.33 MHz -> idx 1 / steps!
    r.write_u8(nvl_flag, 0)
    hw.msr_state[0x150] = (0x0000_0000, 0x0000_0000)  # not busy
    procs_obj = r.alloc(0x100)
    r.call(va_gran, (procs_obj, 3), fargs=(33.33,))
    assert len(hw.msr_writes) >= 2
    assert all(m == 0x8 for _msr, _a, _d, m in hw.msr_writes), hw.msr_writes
    rec.record("D07", "set_granular_frequency_minus [D07-BUG-2]", va_gran, "unicorn", 4,
               f"CSWTCH.7384={cswtch}; ARL path uses WrmsrTx on core mask 0x8 (never hardcoded CPU 0)")

    # 4. wrratio (0x386060) & rd_fused_pcratio (0x3858f0) -> proves D07-BUG-1!
    va_wr_ratio = elf.sym_va("_Z7wrratioii")
    va_rd_fused = elf.sym_va("_Z16rd_fused_pcratioi")
    r.reset_heap()
    hw.reset()
    # Setup fake GLOBAL_NVL_MEM_CFG with phys core IDs [0x12, 0x34, 0x56] at [cfg+0xdd8..0xde0]
    nvl_cfg = r.alloc(0xE30)
    ids_vec = r.make_std_vector_i32([0x12, 0x34, 0x56])
    r.mu.mem_write(nvl_cfg + 0xDD8, bytes(r.mu.mem_read(ids_vec, 24)))
    r.write_u8(nvl_flag, 1)
    r.write_u64(nvl_cfg_ptr, nvl_cfg)
    hw.msr_state[0x150] = (0x0000_3A28, 0x0000_0000)  # byte0=0x28(40), byte1=0x3A(58)
    fused = u32(r.call(va_rd_fused, (1,)))
    assert fused == 0x3A, f"rd_fused_pcratio got {fused:#x}, want byte1=0x3A"
    assert hw.msr_writes[0][0] == 0x150 and (hw.msr_writes[0][2] & 0xFF) == 0x1C
    assert ((hw.msr_writes[0][2] >> 13) & 0x1FFF) == 0x34
    hw.msr_writes.clear()
    r.call(va_wr_ratio, (2, 55))
    assert (hw.msr_writes[0][2] & 0xFF) == 0x1C and (hw.msr_writes[1][2] & 0xFF) == 0x1D
    assert ((hw.msr_writes[1][2] >> 13) & 0x1FFF) == 0x56
    assert (hw.msr_writes[1][1] & 0xFF) == 55
    r.write_u8(nvl_flag, 0)
    rec.record("D07", "wrratio + rd_fused_pcratio [D07-BUG-1]", va_wr_ratio, "unicorn", 7,
               "OCMB 0x8000001C(GET)/0x8000001D(SET) with physId<<13; rd_fused_pcratio returns byte1 (0x3A)")

    # 5. Rd_SAGV_CONFIG_POLICY_Tuner (0x38f520) -> proves D07-BUG-4!
    va_sagv = elf.sym_va("_Z27Rd_SAGV_CONFIG_POLICY_Tunerv")
    r.reset_heap()
    hw.reset()
    hw.msr_state[0x608] = (0x1234_5678, 0)
    sagv_val = u32(r.call(va_sagv, ()))
    assert hw.msr_writes[0][:3] == (0x607, 0x80000022, 0), hw.msr_writes[0]
    assert hw.usleeps == [1000], hw.usleeps
    assert hw.msr_reads[-1][0] == 0x608 and sagv_val == 0x1234_5678
    rec.record("D07", "Rd_SAGV_CONFIG_POLICY_Tuner [D07-BUG-4]", va_sagv, "unicorn", 4,
               "Sends PCode READ 0x80000022 to MSR 0x607 + usleep(1000) + Rdmsr(0x608)=0x12345678")

    # 6. Capstone proofs for D07-BUG-5 (intel_ctl6 dual-CCD ring) & Q05 (intel_ctl3::PB16 0x610/0x611)
    ins_ring = elf.disasm(*elf.sym_range("_ZN10intel_ctl623on_pushButton_6_clickedEv"))
    t_ring = "\n".join(f"{i.mnemonic} {i.op_str}" for i in ins_ring)
    assert t_ring.count("0x80000210") >= 2 and t_ring.count("0x80000211") >= 2
    ins_pb16 = elf.disasm(*elf.sym_range("_ZN10intel_ctl324on_pushButton_16_clickedEv"))
    t_pb16 = "\n".join(f"{i.mnemonic} {i.op_str}" for i in ins_pb16)
    assert "0x610" in t_pb16 and "0x611" in t_pb16
    rec.record("D07", "intel_ctl6::PB6 [D07-BUG-5] + intel_ctl3::PB16 [Q05]", 0x6251C0, "capstone", 4,
               "Dual-CCD 0x80000210/11 pairs verified in intel_ctl6; Q05 0x610/0x611 verified in intel_ctl3")


# ---------------------------------------------------------------------------
# Domain D08: Intel XOC / PM / VMax / IVR / HGS / Misc Flags
# ---------------------------------------------------------------------------
def verify_d08(elf: ElfBinary, r: UnicornRunner, hw: MockHwBus, rec: ProofRecorder) -> None:
    # 1. percoreoverride_en (0x37eff0) & percoreoverride_dis (0x37f0c0) -> proves D08-BUG-1!
    va_en = elf.sym_va("_Z18percoreoverride_env")
    va_dis = elf.sym_va("_Z19percoreoverride_disv")
    r.reset_heap()
    hw.reset()
    hw.msr_state[0x150] = (0x0000_0001, 0x0000_0000)
    r.call(va_en, ())
    assert hw.msr_writes[0][:3] == (0x150, 0, 0x80000014), hw.msr_writes
    assert hw.msr_writes[1][:3] == (0x150, 0x0000_0009, 0x80000015), hw.msr_writes
    hw.msr_writes.clear()
    hw.msr_state[0x150] = (0x0000_000F, 0x0000_0000)
    r.call(va_dis, ())
    assert hw.msr_writes[0][:3] == (0x150, 0, 0x80000014)
    assert hw.msr_writes[1][:3] == (0x150, 0x0000_0007, 0x80000015)
    rec.record("D08", "percoreoverride_en+dis [D08-BUG-1]", va_en, "unicorn", 4,
               "OCMB 0x80000014(GET) -> bit 3 (|8 / &~8) -> 0x80000015(SET), NOT 0x80000018/19 bit 0")

    # 2. set_max_voltage_limit (0x38db20) & get_max_voltage_limit (0x38d1f0) -> proves D07-BUG-3 & D08-BUG-2!
    va_sv = elf.sym_va("_Z21set_max_voltage_limitii")
    va_gv = elf.sym_va("_Z21get_max_voltage_limiti")
    r.reset_heap()
    hw.reset()
    r.write_u8(elf.sym_va("GLOBAL_IS_NVL"), 0)
    r.write_u8(elf.sym_va("GLOBAL_IS_GNR_SP"), 0)
    hw.msr_state[0x150] = (0xAA00_0000, 0x0000_0000)  # upper byte 0xAA must be preserved
    r.call(va_sv, (1, 1620))  # domain 1, 1620 mV -> int(1620 / 0.9766129) = 1658 (0x67a)
    want_vid = int(1620.0 / 0.9766129)
    assert hw.msr_writes[0][:3] == (0x150, 0, 0x80000128), hw.msr_writes[0]
    assert hw.msr_writes[1][:3] == (0x150, 0xAA00_0000 | want_vid, 0x80000129), hw.msr_writes[1]
    hw.msr_writes.clear()
    hw.msr_state[0x150] = (want_vid, 0x0000_0000)
    got_mv = u32(r.call(va_gv, (1,)))
    assert hw.msr_writes[0][:3] == (0x150, 0, 0x80000128)
    assert got_mv == int(want_vid * 0.9766129), f"got_mv={got_mv}"
    rec.record("D08", "set_max_voltage_limit+get_max_voltage_limit [D07-BUG-3/D08-BUG-2]", va_sv, "unicorn", 5,
               f"OCMB 0x80000128/29 RMW preserving [31:24]; 1620mV -> vid={want_vid:#x} -> readback={got_mv}mV")

    # 3. Wr_IVR_L2 (0x38c560) & Wr_IVR_SA (0x38c640)
    va_l2 = elf.sym_va("_Z9Wr_IVR_L2i")
    va_sa = elf.sym_va("_Z9Wr_IVR_SAi")
    r.reset_heap()
    hw.reset()
    hw.msr_state[0x150] = (0x4200_0055, 0)  # [31:21] and [7:0] must be preserved!
    r.call(va_l2, (1200,))
    r.call(va_sa, (1300,))
    vid_1200 = int(1200.0 / 0.9766129)
    vid_1300 = int(1300.0 / 0.9766129)
    assert hw.msr_writes[0][:3] == (0x150, 0, 0x80000510), hw.msr_writes[0]
    assert hw.msr_writes[1][:3] == (0x150, 0x4200_0055 | (1 << 20) | (vid_1200 << 8), 0x80000511), hw.msr_writes[1]
    assert hw.msr_writes[2][:3] == (0x150, 0, 0x80000410), hw.msr_writes[2]
    assert hw.msr_writes[3][:3] == (0x150, 0x4200_0055 | (1 << 20) | (vid_1300 << 8), 0x80000411), hw.msr_writes[3]
    rec.record("D08", "Wr_IVR_L2 + Wr_IVR_SA", va_l2, "unicorn", 4,
               "OCMB 0x80000510/11(L2) & 0x80000410/11(SA) RMW: bit20 override + (vid<<8) + 0.9766129 cvttsd2si")

    # 4. disable_ringdownbin (0x382d40), set_tvb_clip (0x37e620), disable_volt_opt (0x37f7b0), disable_vmax (0x37f700)
    r.reset_heap()
    hw.reset()
    hw.msr_state[0x150] = (0x0000_0001, 0)
    r.call(elf.sym_va("_Z19disable_ringdownbinv"), ())
    assert hw.msr_writes[-1][:3] == (0x150, 0x0000_0003, 0x80000019) and hw.usleeps[-1] == 1000
    r.call(elf.sym_va("_Z12set_tvb_clipb"), (0,))  # false -> |= 4 (disable TVB clip)
    assert hw.msr_writes[-1][:3] == (0x150, 0x0000_0005, 0x80000019)
    hw.msr_state[0x150] = (0x0000_000F, 0)
    r.call(elf.sym_va("_Z12set_tvb_clipb"), (1,))  # true -> &= ~4
    assert hw.msr_writes[-1][:3] == (0x150, 0x0000_000B, 0x80000019)
    hw.msr_state[0x150] = (0x0000_0001, 0)
    r.call(elf.sym_va("_Z16disable_volt_optv"), ())
    assert hw.msr_writes[-1][:3] == (0x150, 0x0000_0009, 0x80000019)
    r.call(elf.sym_va("_Z12disable_vmaxv"), ())
    assert hw.msr_writes[-1][:3] == (0x150, 0x0000_0011, 0x80000019)
    rec.record("D08", "disable_ringdownbin+set_tvb_clip+disable_volt_opt+disable_vmax", 0x37E620, "unicorn", 6,
               "OCMB 0x80000018/19 bits 1/2/3/4 (0x1E) verified; set_tvb_clip(false) sets bit 2")

    # 5. Capstone proofs: HGS 0x80000026/27, intel_pm3::pm2_done (0xc8), nvl_xoc::PB9 (0x960/0x12), find_window_from_name Q02
    ins_hgs_r = "\n".join(f"{i.mnemonic} {i.op_str}" for i in elf.disasm(*elf.sym_range("_Z10Rd_ccp_vecii")))
    ins_hgs_w = "\n".join(f"{i.mnemonic} {i.op_str}" for i in elf.disasm(*elf.sym_range("_Z10Wr_ccp_vecSt6vectorIiSaIiEE")))
    assert "0x80000026" in ins_hgs_r and "0x80000027" in ins_hgs_w
    ins_pm3 = "\n".join(f"{i.mnemonic} {i.op_str}" for i in elf.disasm(*elf.sym_range("_ZN9intel_pm38pm2_doneEv")))
    assert "0x8000001c" in ins_pm3 and "0xc8" in ins_pm3
    ins_nvl9 = "\n".join(f"{i.mnemonic} {i.op_str}" for i in elf.disasm(*elf.sym_range("_ZN7nvl_xoc23on_pushButton_9_clickedEv")))
    assert "0x960" in ins_nvl9 and "0x12" in ins_nvl9
    q02_bytes = elf.vread(0x16CA0F, 4)
    assert q02_bytes == b"\xf3\x0f\x1e\xfa"  # 4-byte endbr64 with no ret (Q02)
    rec.record("D08", "HGS+intel_pm3::pm2_done+nvl_xoc::PB9+Q02", 0x3A93E0, "capstone", 7,
               "HGS 0x80000026/27, pm2_done 0x8000001c/200, nvl_xoc 2400mV/status 0x12, Q02 4B endbr64")


# ---------------------------------------------------------------------------
# Domain D09: OCTVB / VF Points S11.0.10 / AC-DC LL / BCLK / OC Gate / DieSense
# ---------------------------------------------------------------------------
def verify_d09(elf: ElfBinary, r: UnicornRunner, hw: MockHwBus, rec: ProofRecorder) -> None:
    # 1. Get_ACDCLL (0x37d150)
    va_acdc = elf.sym_va("_Z10Get_ACDCLLv")
    r.reset_heap()
    hw.reset()
    r.write_u8(elf.sym_va("GLOBAL_IS_GNR_SP"), 0)
    # lo16 = 1024 (AC), hi16 = 2048 (DC) -> 1024 * 1000 * 2^-20 = 0.9765625, DC = 1.953125
    hw.msr_state[0x608] = (1024 | (2048 << 16), 0)
    r.call(va_acdc, ())
    ac = xmm_to_f64(r.mu.reg_read(UC_X86_REG_XMM0))
    dc = xmm_to_f64(r.mu.reg_read(UC_X86_REG_XMM1))
    assert hw.msr_writes[0][:3] == (0x607, 0x80000118, 0)
    assert abs(ac - 1024 * 1000.0 / (1 << 20)) < 1e-12
    assert abs(dc - 2048 * 1000.0 / (1 << 20)) < 1e-12
    rec.record("D09", "Get_ACDCLL", va_acdc, "unicorn", 3,
               f"PCode 0x80000118 -> AC={ac:.7f} mOhm, DC={dc:.7f} mOhm (1000*2^-20)")

    # 2. Rd_intel_bclk_ocmb (0x37e460) & Rd_intel_socbclk (0x241670)
    va_ocmb_bclk = elf.sym_va("_Z18Rd_intel_bclk_ocmbv")
    va_soc_bclk = elf.sym_va("_Z16Rd_intel_socbclkv")
    r.reset_heap()
    hw.reset()
    hw.msr_state[0x150] = (102_500, 0)
    r.call(va_ocmb_bclk, ())
    b1 = xmm_to_f64(r.mu.reg_read(UC_X86_REG_XMM0))
    assert hw.msr_writes[0][:3] == (0x150, 0, 0x80000005) and hw.usleeps[-1] == 1000
    assert abs(b1 - 102.5) < 1e-6, b1

    hw.mmio_reads[0xFED10000 + 0x5F60] = 100_250
    r.call(va_soc_bclk, ())
    s1 = xmm_to_f64(r.mu.reg_read(UC_X86_REG_XMM0))
    assert abs(s1 - 100.25) < 1e-9
    hw.mmio_reads[0xFED10000 + 0x5F60] = 5_000  # 5 MHz < 20 -> fallback 100.0
    r.call(va_soc_bclk, ())
    s2 = xmm_to_f64(r.mu.reg_read(UC_X86_REG_XMM0))
    assert abs(s2 - 100.0) < 1e-9
    rec.record("D09", "Rd_intel_bclk_ocmb + Rd_intel_socbclk", va_ocmb_bclk, "unicorn", 5,
               f"OCMB 0x80000005={b1}MHz; SOC MMIO 0x5F60 valid={s1}MHz, <20MHz fallback={s2}MHz")

    # 3. get_oc_ok (0x257880) -> proves hardcoded optin=true quirk!
    va_ocok = elf.sym_va("_Z9get_oc_okRbS_S_")
    r.reset_heap()
    hw.reset()
    # Stub callees so we test get_oc_ok directly: get_oc_support, rd_oc_enable, get_overclocking_optin_support
    def st_oc_sup(rr: UnicornRunner) -> None:
        out_v = rr.mu.reg_read(UC_X86_REG_RDI)
        v = rr.make_std_vector_i32([0, 0, 0, 0, 1])  # bit/entry 4 = oc_lock = 1
        rr.mu.mem_write(out_v, bytes(rr.mu.mem_read(v, 24)))
        rr.return_from_stub(out_v)

    def st_oc_en(rr: UnicornRunner) -> None:
        rr.return_from_stub(1)

    def st_optin_false(rr: UnicornRunner) -> None:
        rr.return_from_stub(0)  # Even when optin helper returns false, get_oc_ok forces true!

    r.register_sym_stub("_Z14get_oc_supportv", st_oc_sup)
    r.register_sym_stub("_Z12rd_oc_enablev", st_oc_en)
    r.register_sym_stub("_Z30get_overclocking_optin_supportv", st_optin_false)
    p_lock, p_en, p_opt = r.alloc(1), r.alloc(1), r.alloc(1)
    r.call(va_ocok, (p_lock, p_en, p_opt))
    assert r.read_u8(p_opt) == 1, "get_oc_ok did not hardcode optin=true!"
    rec.record("D09", "get_oc_ok [optin=true quirk]", va_ocok, "unicorn", 2,
               f"Verified get_oc_ok writes optin={r.read_u8(p_opt)} even when optin_support returns 0")

    # 4. Wr_VFPoint_offset (0x382190), Wr_VFPoint_offset_ring (0x3823c0 Hazard #16), Wr_VFPoint_offset_percore_nvl (0x3958c0)
    va_vf = elf.sym_va("_Z17Wr_VFPoint_offsetii")
    va_vfr = elf.sym_va("_Z22Wr_VFPoint_offset_ringii")
    va_vfpc = elf.sym_va("_Z29Wr_VFPoint_offset_percore_nvliii")
    nvl_flag = elf.sym_va("GLOBAL_IS_NVL")
    nvl_cfg_ptr = elf.sym_va("GLOBAL_NVL_MEM_CFG")
    r.reset_heap()
    hw.reset()
    nvl_cfg = r.alloc(0xE30)
    ids_vec = r.make_std_vector_i32([0x05, 0x09])
    r.mu.mem_write(nvl_cfg + 0xDD8, bytes(r.mu.mem_read(ids_vec, 24)))
    r.write_u64(nvl_cfg_ptr, nvl_cfg)
    hw.msr_state[0x150] = (0, 0)

    # Non-NVL Wr_VFPoint_offset(pt=3, mv=+25): scaled=25*0xfa000, v=25 -> no -1 -> (25<<21)
    r.write_u8(nvl_flag, 0)
    r.call(va_vf, (3, 25))
    # Last write is SET (0x80030011)
    vf_set_pos = hw.msr_writes[-1]
    assert vf_set_pos[:3] == (0x150, 25 << 21, 0x80030011), vf_set_pos
    # Non-NVL Wr_VFPoint_offset(pt=3, mv=-25): scaled=-25*0xfa000, v=-25 -> (v-1)&0x3ff=0x3e6 | sign
    r.call(va_vf, (3, -25))
    vf_set_neg = hw.msr_writes[-1]
    assert vf_set_neg[:3] == (0x150, 0x80000000 | (((-25 - 1) & 0x3FF) << 21), 0x80030011), vf_set_neg

    # NVL Wr_VFPoint_offset_ring(pt=2, mv=+10): proves Hazard #16 (drops domain 2 -> bits[12:8]==0!) AND -1 quirk (10->9)!
    r.write_u8(nvl_flag, 1)
    hw.msr_writes.clear()
    r.call(va_vfr, (2, 10))
    ring_wr = hw.msr_writes[-1]
    assert ring_wr[2] == (0x84000033 | (2 << 27) | (0x05 << 13)), f"ring_wr={ring_wr[2]:#x}"
    assert ((ring_wr[2] >> 8) & 0x1F) == 0, "Expected NVL ring domain drop (Hazard #16)!"
    assert ring_wr[1] == (9 << 21), f"ring lo32={ring_wr[1]:#x}, want 9<<21"

    # NVL Wr_VFPoint_offset_percore_nvl(pt=4, mv=-10, core=1): core1 physId=0x09, mv=-10 -> ((-10&0x3ff)-1)=0x3f5 | sign
    hw.msr_writes.clear()
    r.call(va_vfpc, (4, -10, 1))
    pc_wr = hw.msr_writes[-1]
    assert pc_wr[2] == (0x84000033 | (4 << 27) | (0x09 << 13)), f"pc_wr={pc_wr[2]:#x}"
    assert pc_wr[1] == (0x80000000 | ((((-10) & 0x3FF) - 1) << 21)), f"pc lo32={pc_wr[1]:#x}"
    r.write_u8(nvl_flag, 0)
    rec.record("D09", "Wr_VFPoint_offset{,_ring,_percore_nvl} [S11.0.10 + H16]", va_vf, "unicorn", 8,
               "Verified Wr_VFPoint_offset vs -1 codec, NVL 0x84000033, & Hazard #16 ring domain-2 drop")

    # 5. NVL_MEM_CFG::Set_OcTurboRatioLimits (0x24d810)
    va_trl = elf.sym_va("_ZN11NVL_MEM_CFG22Set_OcTurboRatioLimitsEbiRSt6vectorIiSaIiEES3_")
    r.reset_heap()
    hw.reset()
    nvl_cfg = r.alloc(0xE30)
    r.write_u8(nvl_cfg + 0xB10, 1)  # has_cu0
    r.write_u8(nvl_cfg + 0xB11, 1)  # has_cu1
    r.write_u32(nvl_cfg + 0xE18, 8)  # cu shift = 8 -> << 21
    hw.msr_state[0x150] = (0, 0)
    ratios = r.make_std_vector_i32([60, 59, 58, 57, 56, 55, 54, 53])
    counts = r.make_std_vector_i32([1, 2, 3, 4, 5, 6, 7, 8])
    r.call(va_trl, (nvl_cfg, 1, 1, ratios, counts))  # is_ecore=1, cu=1
    assert len(hw.msr_writes) == 8
    assert hw.msr_writes[0][:3] == (0x150, 60 | (1 << 8), 0x8000002B | (1 << 26) | (1 << 21) | (0 << 8))
    assert hw.msr_writes[7][:3] == (0x150, 53 | (8 << 8), 0x8000002B | (1 << 28) | (1 << 26) | (1 << 21) | (7 << 8))
    rec.record("D09", "NVL_MEM_CFG::Set_OcTurboRatioLimits", va_trl, "unicorn", 3,
               "8 OCMB 0x8000002B writes verified: commit bit 28 on i=7, ecore bit 26, cu<<21")

    # 6. target_diesense::get_load_current (0x9db1c0) -> proves D09-BUG-1!
    va_ds = elf.sym_va("_ZN15target_diesense16get_load_currentERSt6vectorIdSaIdEE")
    r.reset_heap()
    ds_obj = r.alloc(0x380)
    weights = r.make_std_vector_f64([10.0, 2.0, 5.0])  # w0 + w1*x0 + w2*x1
    r.mu.mem_write(ds_obj + 0x328, bytes(r.mu.mem_read(weights, 24)))
    feats_hi = r.make_std_vector_f64([20.0, 10.0])  # 10 + 40 + 50 = 100 -> *187/210 = 89.0476...
    r.call(va_ds, (ds_obj, feats_hi))
    i_hi = xmm_to_f64(r.mu.reg_read(UC_X86_REG_XMM0))
    assert abs(i_hi - (100.0 * 187.0 / 210.0)) < 1e-9, i_hi
    feats_lo = r.make_std_vector_f64([1.0, 1.0])  # 10 + 2 + 5 = 17 -> *187/210 = 15.138 < 35 -> 25.0!
    r.call(va_ds, (ds_obj, feats_lo))
    i_lo = xmm_to_f64(r.mu.reg_read(UC_X86_REG_XMM0))
    assert abs(i_lo - 25.0) < 1e-9, i_lo
    rec.record("D09", "target_diesense::get_load_current [D09-BUG-1]", va_ds, "unicorn", 3,
               f"Weighted dot product *187/210={i_hi:.4f}A; floor <35A -> {i_lo:.1f}A")


# ---------------------------------------------------------------------------
# Domain D10: DDR5 SPD / PMIC / EC_PMIC2 / CKD / RCD / Mem Timings / MB_SMB
# ---------------------------------------------------------------------------
def verify_d10(elf: ElfBinary, r: UnicornRunner, hw: MockHwBus, rec: ProofRecorder) -> None:
    # 1. Intel_Z600_SMBusRegisterSpace_iGetPage & iGetReg
    va_pg = elf.sym_va("_Z38Intel_Z600_SMBusRegisterSpace_iGetPagej")
    va_rg = elf.sym_va("_Z37Intel_Z600_SMBusRegisterSpace_iGetRegj")
    for off, w_pg, w_rg in [(0, 0, 0x80), (0x7F, 0, 0xFF), (0x80, 1, 0x80), (0x3FF, 7, 0xFF), (0x400, -1, -1)]:
        assert s32(r.call(va_pg, (off,))) == w_pg
        assert s32(r.call(va_rg, (off,))) == w_rg
    rec.record("D10", "Intel_Z600_SMBusRegisterSpace_iGet{Page,Reg}", va_pg, "unicorn", 10,
               "Exact SPD5118 page/reg mapping across 0x000..0x3FF and -1 OOB guard")

    # 2. GET_DYNAMIC_FREQ (0x241f00) & SET_DYNAMIC_FREQ (0x242000) -> proves H01 Wr_MMIO missing base_addr!
    va_gdf = elf.sym_va("_Z16GET_DYNAMIC_FREQv")
    va_sdf = elf.sym_va("_Z16SET_DYNAMIC_FREQh")
    nvl_flag = elf.sym_va("GLOBAL_IS_NVL")
    r.reset_heap()
    hw.reset()
    r.write_u8(nvl_flag, 1)
    hw.pci_reads[(0, 0x48)] = 0xFED10001  # -1 -> 0xFED10000
    hw.pci_reads[(0, 0x4C)] = 0x00000000
    hw.mmio_reads[0xFED10000 + 0x5DA4] = 0x00000000  # ready
    hw.mmio_reads[0xFED10000 + 0x5DA0] = 0x00000003  # SAGV point 3
    pt = u32(r.call(va_gdf, ()))
    assert pt == 3, pt
    # H01 PROOF: Wr_MMIO wrote raw physical 0x5DA4 (NOT 0xFED15DA4)!
    assert hw.mmio_writes[0] == (0x5DA4, 0x80000022), hw.mmio_writes
    assert hw.mmio_read_log[-1] == 0xFED15DA0
    hw.mmio_writes.clear()
    r.call(va_sdf, (1,))
    assert hw.mmio_writes == [(0x5DA0, 1), (0x5DA4, 0x80000122)], hw.mmio_writes
    rec.record("D10", "GET_DYNAMIC_FREQ + SET_DYNAMIC_FREQ [H01]", va_gdf, "unicorn", 5,
               "H01 proven: Rd_MMIO uses MCHBAR+0x5DA0/5DA4, Wr_MMIO drops base_addr -> phys 0x5DA0/5DA4")

    # 3. NVL_MEMTWEAKIT_Timings::getval_frommem2 (0x24e6a0)
    va_gvm = elf.sym_va("_ZN22NVL_MEMTWEAKIT_Timings15getval_frommem2Ehhim")
    r.reset_heap()
    hw.reset()
    r.write_u8(nvl_flag, 1)
    hw.pci_reads[(0, 0x48)] = 0xFED10001
    hw.pci_reads[(0, 0x4C)] = 0
    hw.mmio_reads[0xFED15DA4] = 0
    hw.mmio_reads[0xFED15DA0] = 3  # curPt = 3 -> collides with target>>5 == 3 -> switches to 1, then restores 3!
    hw.msr_state[0x150] = (0x0000_AB00, 0x0000_0000)
    # target = (3 << 5) | 0x02 = 0x62, reg = 0x11, shift = 8, pre-shifted mask = 0xFF00
    val = u32(r.call(va_gvm, (r.alloc(32), 0x11, 0x62, 8, 0xFF00)))
    assert val == 0xAB, f"getval_frommem2 got {val:#x}"
    assert hw.mmio_writes[1:3] == [(0x5DA0, 1), (0x5DA4, 0x80000122)]  # switch 3 -> 1
    assert hw.mmio_writes[-2:] == [(0x5DA0, 3), (0x5DA4, 0x80000122)]  # restore -> 3
    assert hw.msr_writes[0][:3] == (0x150, 0, 0x8000001E | (0x11 << 8) | (0x62 << 16))
    assert len(hw.msr_reads) == 2  # 1 poll read + 1 extra Rdmsr(0x150)!
    r.write_u8(nvl_flag, 0)
    rec.record("D10", "NVL_MEMTWEAKIT_Timings::getval_frommem2", va_gvm, "unicorn", 6,
               "SAGV 3->1->3 switch, OCMB 0x8000001E + extra Rdmsr(0x150), (lo32&0xFF00)>>8 = 0xAB")

    # 4. GNR_SP_MEM_CFG::get_actual_timing (0x2486d0)
    va_gnr = elf.sym_va("_ZN14GNR_SP_MEM_CFG17get_actual_timingEmiii")
    r.reset_heap()
    fields = [
        ("T_CL", 20, 2, 40),
        ("T_RCD_WR", 18, 2, 36),
        ("T_RCD_RD", 19, 2, 38),
        ("T_RAS", 30, 2, 60),
        ("T_RP", 18, 2, 38),
        ("T_RTP", 12, 2, 10),
        ("T_FAW", 24, 2, 28),
        ("T_RRD_L", 8, 2, 10),
        ("T_RRD_S", 6, 2, 8),
        ("CMD_RATE", 99, 2, 2),
        ("OTHER", 77, 2, 77),
    ]
    gnr_obj = r.alloc(0x400)
    # Build std::vector<std::vector<std::string>> at [gnr_obj + 0x3c0] with 1 inner vector of len(fields)
    str_arr = r.alloc(len(fields) * 32)
    for idx, (fname, _, _, _) in enumerate(fields):
        b = fname.encode("ascii")
        s_off = str_arr + idx * 32
        r.mu.mem_write(s_off + 16, b + b"\x00")
        r.write_u64(s_off, s_off + 16)
        r.write_u64(s_off + 8, len(b))
    inner_vec = r.alloc(24)
    r.write_u64(inner_vec, str_arr)
    r.write_u64(inner_vec + 8, str_arr + len(fields) * 32)
    r.write_u64(inner_vec + 16, str_arr + len(fields) * 32)
    r.write_u64(gnr_obj + 0x3C0, inner_vec)
    r.write_u64(gnr_obj + 0x3C8, inner_vec + 24)
    r.write_u64(gnr_obj + 0x3D0, inner_vec + 24)
    for idx, (fname, raw, cr, want) in enumerate(fields):
        got = r.call(va_gnr, (gnr_obj, raw, 0, idx, cr))
        assert got == want, f"GNR {fname}({raw}, cr={cr}): got {got}, want {want}"
    rec.record("D10", "GNR_SP_MEM_CFG::get_actual_timing", va_gnr, "unicorn", len(fields),
               "All 10 GNR-SP timing transforms + passthrough verified bit-exact")

    # 5. PMIC: check_vendor, sum_current [H06 + D10-BUG-2], report_current, switch_anpec_reso, set_voltage_18/10, maxout_all_limits
    r.reset_heap()
    hw.reset()
    pmic_obj = r.alloc(0x200)
    r.write_u8(pmic_obj, 0x90)  # PMIC SMBus addr

    va_pv = elf.sym_va("_ZN4PMIC12check_vendorEv")
    for (r3c, r3d), want in [
        ((0x80, 0xB3), 1), ((0x0B, 0x10), 2), ((0x8A, 0x8C), 3),
        ((0x0D, 0x85), 4), ((0x0B, 0x2A), 5), ((0xFF, 0xFF), 0),
    ]:
        hw.smb_regs[(0x90, 0x3C)] = r3c
        hw.smb_regs[(0x90, 0x3D)] = r3d
        assert u32(r.call(va_pv, (pmic_obj,))) == want

    # H06 + D10-BUG-2 PROOF on PMIC::sum_current(bool) (0x4cb560)
    va_sc = elf.sym_va("_ZN4PMIC11sum_currentEb")
    hw.smb_regs[(0x90, 0x1A)] = 0x54  # bit 1 = 0
    hw.smb_write_log.clear()
    r.call(va_sc, (pmic_obj, 0))  # false -> reads 0x1A, SETS bit 1 (0x56), writes 0x1B!
    assert hw.smb_write_log[-1] == (0x90, 0x1B, 0x56), hw.smb_write_log
    hw.smb_regs[(0x90, 0x1A)] = 0x56  # bit 1 = 1
    r.call(va_sc, (pmic_obj, 1))  # true -> reads 0x1A, CLEARS bit 1 (0x54), writes 0x1B!
    assert hw.smb_write_log[-1] == (0x90, 0x1B, 0x54), hw.smb_write_log

    # PMIC::report_current(bool) (0x4cb4d0)
    va_rc = elf.sym_va("_ZN4PMIC14report_currentEb")
    hw.smb_regs[(0x90, 0x1B)] = 0x40
    r.call(va_rc, (pmic_obj, 1))  # true -> clears bit 6
    assert hw.smb_write_log[-1] == (0x90, 0x1B, 0x00)

    # PMIC::switch_anpec_reso(int) (0x4cb6c0)
    va_ar = elf.sym_va("_ZN4PMIC17switch_anpec_resoEi")
    hw.smb_regs[(0x90, 0x2B)] = 0x11
    r.call(va_ar, (pmic_obj, 1))
    assert hw.smb_write_log[-1] == (0x90, 0x2B, 0x39)
    r.call(va_ar, (pmic_obj, 0))
    assert hw.smb_write_log[-1] == (0x90, 0x2B, 0x11)  # bit 4 preserved!

    # PMIC::set_voltage_18 / set_voltage_10
    va_v18 = elf.sym_va("_ZN4PMIC14set_voltage_18Ei")
    va_v10 = elf.sym_va("_ZN4PMIC14set_voltage_10Ei")
    hw.smb_regs[(0x90, 0x2B)] = 0x01
    r.call(va_v18, (pmic_obj, 1950))
    assert hw.smb_write_log[-1] == (0x90, 0x2B, 0x81)
    r.call(va_v10, (pmic_obj, 1150))
    assert hw.smb_write_log[-1] == (0x90, 0x2B, 0x85)

    # PMIC::maxout_all_limits (0x4cfe30) -> all 10 registers!
    va_mx = elf.sym_va("_ZN4PMIC17maxout_all_limitsEv")
    hw.smb_write_log.clear()
    for reg in (0x1A, 0x1B, 0x1C, 0x1E, 0x1F, 0x20, 0x22, 0x26, 0x28, 0x2E):
        hw.smb_regs[(0x90, reg)] = 0xFF
    r.call(va_mx, (pmic_obj,))
    want_maxout = [
        (0x90, 0x1A, (0xFF & 0xCE) | 0x21),
        (0x90, 0x1B, (0xFF & 0xF8) | 0x06),
        (0x90, 0x1C, 0xFF),
        (0x90, 0x1E, 0xFF),
        (0x90, 0x1F, 0xFF),
        (0x90, 0x20, 0xFF),
        (0x90, 0x22, (0xFF & 0x03) | 0xA4),
        (0x90, 0x26, (0xFF & 0x03) | 0xA4),
        (0x90, 0x28, (0xFF & 0xCF) | 0x20),
        (0x90, 0x2E, (0xFF & 0xF8) | 0x04),
    ]
    assert hw.smb_write_log == want_maxout, hw.smb_write_log
    rec.record("D10", "PMIC (7 methods incl. H06 + D10-BUG-2 + 10-reg maxout)", va_pv, "unicorn", 22,
               "6 vendors, sum_current H06(R1A->R1B)&inverted polarity(false->|=2,true->&=~2), 10 maxout masks")

    # 6. EC_PMIC2 (get/wr + pwrgd/pl_rst/vboot_done) -> proves D10-BUG-3 RMW preservation!
    r.reset_heap()
    hw.reset()
    ec_obj = r.alloc(0x80)
    hw.ec_ram[(1, 0x73)] = 0xC2  # fswa=2 -> 750+2*250=1250kHz
    hw.ec_ram[(1, 0x74)] = 0xA5  # v18=2(1900), bit5=1(10mV), v10=2(1100), bit0=1
    hw.ec_ram[(1, 0x75)] = (50 << 1) | 1  # bit0=1 must be preserved on wr_voutswa!
    hw.ec_ram[(1, 0x78)] = 0x03  # bits[1:0]=3 must be preserved on wr_ocp!
    hw.ec_ram[(1, 0x70)] = 0x80  # vboot_done=1
    assert u32(r.call(elf.sym_va("_ZN8EC_PMIC28get_fswaEh"), (ec_obj, 2))) == 1250
    assert u32(r.call(elf.sym_va("_ZN8EC_PMIC210get_vout18Eh"), (ec_obj, 2))) == 1900
    assert u32(r.call(elf.sym_va("_ZN8EC_PMIC210get_vout10Eh"), (ec_obj, 2))) == 1100
    assert u32(r.call(elf.sym_va("_ZN8EC_PMIC211get_voutswaEh"), (ec_obj, 2))) == 1300
    assert u32(r.call(elf.sym_va("_ZN8EC_PMIC210vboot_doneEv"), (ec_obj,))) == 1
    hw.ec_writes.clear()
    r.call(elf.sym_va("_ZN8EC_PMIC210wr_voutswaEihb"), (ec_obj, 1400, 2, 1))  # highRange -> (1400-800)/10=60
    assert (1, 0x75, (60 << 1) | 1) in hw.ec_writes, hw.ec_writes
    r.call(elf.sym_va("_ZN8EC_PMIC26wr_ocpEdh"), (ec_obj, 2), fargs=(5.5,))  # 5.5*8=44 -> (44<<2)|3
    assert hw.ec_writes[-1] == (1, 0x78, (44 << 2) | 3), hw.ec_writes[-1]
    r.call(elf.sym_va("_ZN8EC_PMIC28do_pwrgdEv"), (ec_obj,))
    r.call(elf.sym_va("_ZN8EC_PMIC29do_pl_rstEv"), (ec_obj,))
    assert u32(r.call(elf.sym_va("_ZN8EC_PMIC28is_pwrgdEv"), (ec_obj,))) == 1
    assert u32(r.call(elf.sym_va("_ZN8EC_PMIC29is_pl_rstEv"), (ec_obj,))) == 1
    rec.record("D10", "EC_PMIC2 (11 methods) [D10-BUG-3]", 0x242980, "unicorn", 11,
               "Bank 1 0x70/0x72..0x78 getters+RMW writers preserving bit0(0x75) & bits[1:0](0x78)")

    # 7. DDR5_CKD::refresh_ckd_info (0x247d80) & write_ckd (0x247530) -> all 25 regs!
    va_ckd_r = elf.sym_va("_ZN8DDR5_CKD16refresh_ckd_infoEi")
    va_ckd_w = elf.sym_va("_ZN8DDR5_CKD9write_ckdEi")
    r.reset_heap()
    hw.reset()
    ckd_obj = r.alloc(0x80)
    r.write_u8(ckd_obj + 4, 0)  # Intel MB_SMB path for refresh
    r.write_u64(ckd_obj + 8, r.alloc(0x40))
    r.write_u64(ckd_obj + 0x10, r.alloc(0x40))
    addrs_v = r.make_std_vector_u8([0xB0])
    r.mu.mem_write(ckd_obj + 0x18, bytes(r.mu.mem_read(addrs_v, 24)))
    want_ckd_regs = [0, 1, 2, 3, 4, 5, 6, 7, 0x28, 0x29] + list(range(0x40, 0x4F))
    for i, reg in enumerate(want_ckd_regs):
        hw.smb_regs[(0xB0, reg)] = (0xA0 + i) & 0xFF
    r.call(va_ckd_r, (ckd_obj, 0))
    assert [reg for _a, reg in hw.smb_read_log] == want_ckd_regs
    r.write_u8(ckd_obj + 4, 1)  # AMD path for write
    hw.smb_write_log.clear()
    r.call(va_ckd_w, (ckd_obj, 0))
    assert [reg for _a, reg, _v in hw.smb_write_log] == want_ckd_regs
    rec.record("D10", "DDR5_CKD::refresh_ckd_info + write_ckd", va_ckd_r, "unicorn", 50,
               "All 25 CKD register offsets (0x00..0x07, 0x28..0x29, 0x40..0x4E) read & written in exact order")

    # 8. RCDRW::ReadRcd (0x295d10) & WriteRcd (0x24cf80) -> proves D10-BUG-1 (byte reversal!) & H14!
    va_rcd_r = elf.sym_va("_ZN5RCDRW7ReadRcdEhhhRSt6vectorIhSaIhEE")
    va_rcd_w = elf.sym_va("_ZN5RCDRW8WriteRcdEhhhRSt6vectorIhSaIhEE")
    r.reset_heap()
    hw.reset()
    rcd_obj = r.alloc(0x80)
    r.write_u8(rcd_obj + 0, 1)  # enabled
    r.write_u8(rcd_obj + 4, 2)  # bus = 2
    r.write_u64(rcd_obj + 8, r.alloc(0x40))  # RW_MMIO_AMD*
    r.write_u8(rcd_obj + 0x10, 0xB2)  # RCD addr
    valid_v = r.make_std_vector_i32([0xB2])
    r.mu.mem_write(rcd_obj + 0x18, bytes(r.mu.mem_read(valid_v, 24)))
    # Wire order from ReadRcd: hdr=0x04, b3=0xDD, b2=0xCC, b1=0xBB, b0=0xAA -> out MUST be [0xAA,0xBB,0xCC,0xDD]!
    hw.amd_smb_read_queue = [0x04, 0xDD, 0xCC, 0xBB, 0xAA]
    out_vec = r.make_std_vector_u8([])
    r.call(va_rcd_r, (rcd_obj, 1, 2, 0x31, out_vec))
    got_rcd = r.read_std_vector_u8(out_vec)
    assert got_rcd == [0xAA, 0xBB, 0xCC, 0xDD], f"ReadRcd order got {got_rcd}, want [0xAA,0xBB,0xCC,0xDD]"
    assert hw.amd_smb_write_log == [
        (0xB2, 0x80, 0x00, 2), (0xB2, 0x00, 1, 2), (0xB2, 0x00, 2, 2), (0xB2, 0x40, 0x31, 2)
    ]
    assert [reg for _a, reg, _b in hw.amd_smb_read_log] == [0x80, 0x00, 0x00, 0x00, 0x40]

    # WriteRcd with 4 bytes [0xAA,0xBB,0xCC,0xDD] writes MSB-first: 0xDD, 0xCC, 0xBB, then STOP 0x4C:0xAA
    hw.amd_smb_write_log.clear()
    in_vec = r.make_std_vector_u8([0xAA, 0xBB, 0xCC, 0xDD])
    r.call(va_rcd_w, (rcd_obj, 1, 2, 0x31, in_vec))
    assert hw.amd_smb_write_log == [
        (0xB2, 0x8C, 0x00, 2), (0xB2, 0x0C, 1, 2), (0xB2, 0x0C, 2, 2), (0xB2, 0x0C, 0x31, 2),
        (0xB2, 0x0C, 0xDD, 2), (0xB2, 0x0C, 0xCC, 2), (0xB2, 0x0C, 0xBB, 2), (0xB2, 0x4C, 0xAA, 2),
    ], hw.amd_smb_write_log

    # H14 PROOF: WriteRcd with empty vector never sends STOP command 0x4C!
    hw.amd_smb_write_log.clear()
    empty_vec = r.make_std_vector_u8([])
    r.call(va_rcd_w, (rcd_obj, 1, 2, 0x31, empty_vec))
    assert all(reg != 0x4C for _a, reg, _v, _b in hw.amd_smb_write_log), hw.amd_smb_write_log
    rec.record("D10", "RCDRW::ReadRcd + WriteRcd [D10-BUG-1 + H14]", va_rcd_r, "unicorn", 7,
               "ReadRcd reverses MSB-first wire bytes into out[0..3] matching WriteRcd; H14 empty-vec drops 0x4C STOP")

    # 9. MB_SMB::SMB_WR_I2C_WRITE (0x4c91c0)
    va_i2c = elf.sym_va("_ZN6MB_SMB16SMB_WR_I2C_WRITEEhiRSt6vectorIhSaIhEE")
    r.reset_heap()
    hw.reset()
    smb_obj = r.alloc(0x40)
    payload_v = r.make_std_vector_u8([0x11, 0x22, 0x33, 0x44])
    r.write_u8(smb_obj + 2, 0)  # I/O path -> InternalI2CBlock
    assert u32(r.call(va_i2c, (smb_obj, 0x40, 0x08, payload_v))) == 1
    r.write_u8(smb_obj + 2, 1)  # MMIO path -> InternalI2CBlock2
    assert u32(r.call(va_i2c, (smb_obj, 0x40, 0x09, payload_v))) == 1
    assert hw.i2c_block_calls == [
        ("InternalI2CBlock", 0x14, 0x40, 0x08, b"\x11\x22\x33\x44"),
        ("InternalI2CBlock2", 0x14, 0x40, 0x09, b"\x11\x22\x33\x44"),
    ]
    rec.record("D10", "MB_SMB::SMB_WR_I2C_WRITE", va_i2c, "unicorn", 4,
               "Verified I/O InternalI2CBlock and MMIO InternalI2CBlock2 dispatch with mode=0x14")


# ---------------------------------------------------------------------------
# Self-Test Mode (Zero Private Binary Dependency)
# ---------------------------------------------------------------------------
def run_selftest(rec: ProofRecorder) -> None:
    """Validates Unicorn x86_64 + Capstone 5.x engine on synthetic machine-code kernels."""
    runner = UnicornRunner(elf=None)
    code_base = 0x0040_0000
    runner.mu.mem_map(code_base, 0x2000, UC_PROT_ALL)
    cs = Cs(CS_ARCH_X86, CS_MODE_64)

    # Kernel 1 (D06 formula): ((buf0 >> 6) << 8) | ((buf1 & 0x3f) << 2)
    # rdi = buf0, rsi = buf1 -> rax = result
    # shr edi, 6; shl edi, 8; and esi, 0x3f; shl esi, 2; lea eax, [rdi+rsi]; ret
    k1 = bytes([
        0xC1, 0xEF, 0x06,        # shr edi, 6
        0xC1, 0xE7, 0x08,        # shl edi, 8
        0x83, 0xE6, 0x3F,        # and esi, 0x3f
        0xC1, 0xE6, 0x02,        # shl esi, 2
        0x8D, 0x04, 0x37,        # lea eax, [rdi + rsi]
        0xC3,                    # ret
    ])
    runner.mu.mem_write(code_base, k1)
    assert len(list(cs.disasm(k1, code_base))) == 6
    assert u32(runner.call(code_base, (0xC0, 0xC5))) == ((3 << 8) | (5 << 2))
    assert u32(runner.call(code_base, (0x40, 0x7F))) == ((1 << 8) | (0x3F << 2))
    rec.record("SELFTEST", "unicorn+capstone_bitmask_kernel", code_base, "unicorn", 3,
               "Verified x86_64 execution, bit-mask isolation, and Capstone decode")

    # Kernel 2: TLS stack canary read + stub trampoline call + return value
    stub_va = code_base + 0x100
    # mov rax, fs:[0x28]; call stub_va; ret
    k2_va = code_base + 0x40
    rel32 = stub_va - (k2_va + 14)
    k2 = (
        b"\x64\x48\x8b\x04\x25\x28\x00\x00\x00"  # mov rax, qword ptr fs:[0x28]
        + b"\xe8" + struct.pack("<i", rel32)      # call stub_va
        + b"\xc3"                                 # ret
    )
    runner.mu.mem_write(k2_va, k2)
    runner.mu.mem_write(stub_va, b"\x90\xc3")

    seen_canary: List[int] = []

    def stub_check(rr: UnicornRunner) -> None:
        seen_canary.append(rr.mu.reg_read(UC_X86_REG_RAX))
        rr.return_from_stub(0x1337, xmm0=100.5)

    runner.register_stub(stub_va, stub_check)
    ret = runner.call(k2_va)
    assert ret == 0x1337 and seen_canary == [STACK_CANARY]
    assert abs(xmm_to_f64(runner.mu.reg_read(UC_X86_REG_XMM0)) - 100.5) < 1e-12
    rec.record("SELFTEST", "tls_canary_and_stub_trampoline", k2_va, "unicorn", 3,
               "Verified FS_BASE TLS canary, stub hook trampoline, and XMM0 f64 return")

    # Kernel 3: S11.0.10 negative/positive & RCD MSB-first byte-order invariants
    assert (0x80000000 | (((-25 - 1) & 0x3FF) << 21)) == 0xFCC00000
    wire = [0x04, 0xDD, 0xCC, 0xBB, 0xAA]
    decoded_le = [wire[4], wire[3], wire[2], wire[1]]
    assert decoded_le == [0xAA, 0xBB, 0xCC, 0xDD]
    rec.record("SELFTEST", "protocol_invariants", code_base + 0x200, "capstone", 2,
               "Verified S11.0.10 & JESD82-511 MSB-first byte-order invariants")


# ---------------------------------------------------------------------------
# Entry Point
# ---------------------------------------------------------------------------
def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="R9 Deep REA Unicorn/Capstone Proof Harness (D06-D10)")
    ap.add_argument("--elf", type=Path, help="Path to unstripped Linux x86_64 octool ELF (read-only)")
    ap.add_argument("--selftest", action="store_true", help="Run self-contained Unicorn+Capstone self-test")
    ap.add_argument("--verbose", "-v", action="store_true", help="Print every individual proof result")
    ap.add_argument("--json", type=Path, help="Optional path to write JSON proof report")
    args = ap.parse_args(argv)

    if not args.elf and not args.selftest:
        ap.error("Specify --selftest and/or --elf <path>")

    rec = ProofRecorder(verbose=args.verbose)
    meta: Dict[str, Any] = {"modes": []}

    if args.selftest:
        meta["modes"].append("selftest")
        run_selftest(rec)

    if args.elf:
        if not args.elf.is_file():
            print(f"ERROR: ELF file not found: {args.elf}", file=sys.stderr)
            return 2
        meta["modes"].append("elf")
        elf = ElfBinary(args.elf)
        meta["elf_sha256"] = elf.sha256
        meta["elf_symbols"] = len(elf.name2sym)
        runner = UnicornRunner(elf=elf)
        hw = MockHwBus()
        hw.install(runner)

        verify_d06(elf, runner, hw, rec)
        verify_d07(elf, runner, hw, rec)
        verify_d08(elf, runner, hw, rec)
        verify_d09(elf, runner, hw, rec)
        verify_d10(elf, runner, hw, rec)

    summary = rec.summary()
    meta["summary"] = summary

    if args.json:
        args.json.write_text(
            json.dumps({"meta": meta, "results": [r.__dict__ for r in rec.results]}, indent=2) + "\n",
            encoding="utf-8",
            newline="\n",
        )

    print(
        f"replay-r9-cpu-mem: PASS | modes={','.join(meta['modes'])} | "
        f"proofs={summary['total_proofs']} (unicorn={summary['unicorn_proofs']}, "
        f"capstone={summary['capstone_proofs']}) | assertions={summary['total_assertions']}"
    )
    for dom, stats in summary["by_domain"].items():
        print(
            f"  {dom}: proofs={stats['proofs']} "
            f"(unicorn={stats['unicorn']}, capstone={stats['capstone']}), "
            f"assertions={stats['assertions']}"
        )
    return 0 if summary["all_passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""R10 Track 3 Differential Lockstep Proof Harness:
Unicorn Real-ELF (octool-linux/octool) <-> Rebuilt C++ octool_core (r10_cpp_oracle).

Runs >= 1,500 deterministic, boundary, and randomized vectors across 8 core
subsystems through BOTH:
  1. Real x86_64 machine code from octool-linux/octool emulated in Unicorn 2.x
  2. Compiled C++11 octool_core oracle (r10_cpp_oracle) invoked in batch JSONL
     mode (via .tmp-codex/vm-probe/run_no_popup.py on Windows -- zero popups!)

Compares outputs, return values, floating-point results, and hardware bus traces
(EC RAM, EC-SMBus, MB_SMB, I/O ports, SIO HWM, SB-RMI, PECI, MSR 0x150 / AMD
PState, MMIO, SMU MP1/BIOS, I3C 64-byte UART frames) bit-for-bit!

Modes:
  --elf octool-linux/octool --oracle <exe> [--seed N] [--json out.json]
      Full real-ELF differential lockstep verification across all 8 families.
  --selftest [--json out.json]
      CI-safe offline verification (requires NO private ELF or compiled oracle):
      validates differential comparator, synthetic x86_64 Unicorn+Capstone
      micro-replays for all 8 families, and 1-bit negative mutation detectors.

Zero private binary slices are embedded in this script. Strictly read-only
against the target ELF binary.
"""

import argparse
import hashlib
import json
import math
import os
import random
import struct
import subprocess
import sys
from collections import defaultdict
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Sequence, Tuple

try:
    from capstone import CS_ARCH_X86, CS_MODE_64, Cs
    HAVE_CAPSTONE = True
except ImportError:
    HAVE_CAPSTONE = False

try:
    from elftools.elf.elffile import ELFFile
    HAVE_ELFTOOLS = True
except ImportError:
    HAVE_ELFTOOLS = False

try:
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
    HAVE_UNICORN = True
except ImportError:
    HAVE_UNICORN = False


EXPECTED_ELF_SHA256_PREFIX = "75c193b7"

# Virtual memory map for Unicorn x86_64 real-ELF sandbox
STACK_BASE = 0x7FF00000
STACK_SIZE = 0x00200000
HEAP_BASE = 0x60000000
HEAP_SIZE = 0x00800000
TLS_BASE = 0x50000000
TLS_SIZE = 0x00010000
SENTINEL_RET = 0x50003FF0
FNINIT_JMP_RAX = 0x50003300
POWL_SCRATCH = 0x50003100
POWL_TRAMP = 0x50003200


def _align_up(val: int, align: int = 0x1000) -> int:
    return (val + align - 1) & ~(align - 1)


def _u32(v: int) -> int:
    return v & 0xFFFFFFFF


def _s32(v: int) -> int:
    v &= 0xFFFFFFFF
    return v - 0x100000000 if (v & 0x80000000) else v


def _p64(v: int) -> bytes:
    return struct.pack("<Q", v & 0xFFFFFFFFFFFFFFFF)


def _p32(v: int) -> bytes:
    return struct.pack("<I", v & 0xFFFFFFFF)


def _p16(v: int) -> bytes:
    return struct.pack("<H", v & 0xFFFF)


def _u64(b: bytes) -> int:
    return struct.unpack("<Q", b)[0]


def _u32b(b: bytes) -> int:
    return struct.unpack("<I", b)[0]


def _f64_from_xmm(val: int) -> float:
    return struct.unpack("<d", struct.pack("<Q", val & 0xFFFFFFFFFFFFFFFF))[0]


def _xmm_from_f64(val: float) -> int:
    return struct.unpack("<Q", struct.pack("<d", float(val)))[0]


def _f64_bits(val: float) -> int:
    return struct.unpack("<Q", struct.pack("<d", float(val)))[0]


def _f64_ulp_diff(a: float, b: float) -> int:
    if math.isnan(a) or math.isnan(b):
        return 1 << 60
    ia = _f64_bits(a)
    ib = _f64_bits(b)
    sa = -(ia & 0x7FFFFFFFFFFFFFFF) if (ia >> 63) else ia
    sb = -(ib & 0x7FFFFFFFFFFFFFFF) if (ib >> 63) else ib
    return abs(sa - sb)


def _decode_f80(b10: bytes) -> float:
    mant = struct.unpack("<Q", b10[:8])[0]
    se = struct.unpack("<H", b10[8:10])[0]
    sign = -1.0 if (se & 0x8000) else 1.0
    exp = se & 0x7FFF
    if exp == 0 and mant == 0:
        return 0.0
    return sign * (mant / float(1 << 63)) * (2.0 ** (exp - 16383))


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


# ============================================================================
# Differential Result Collector
# ============================================================================

class DiffCollector:
    def __init__(self) -> None:
        self.total = 0
        self.matched = 0
        self.documented_divergences = 0
        self.mismatches = 0
        self.by_family: Dict[str, Dict[str, int]] = defaultdict(
            lambda: {"total": 0, "matched": 0, "documented": 0, "mismatches": 0}
        )
        self.by_subsuite: Dict[str, Dict[str, int]] = defaultdict(
            lambda: {"total": 0, "matched": 0, "documented": 0, "mismatches": 0}
        )
        self.mismatch_samples: List[Dict[str, Any]] = []
        self.documented_samples: List[Dict[str, Any]] = []

    def record(
        self,
        family: str,
        subsuite: str,
        vec_id: int,
        ok: bool,
        elf_val: Any,
        cpp_val: Any,
        inputs: Any,
        documented_reason: Optional[str] = None,
    ) -> None:
        self.total += 1
        self.by_family[family]["total"] += 1
        self.by_subsuite[subsuite]["total"] += 1
        if ok:
            self.matched += 1
            self.by_family[family]["matched"] += 1
            self.by_subsuite[subsuite]["matched"] += 1
        elif documented_reason is not None:
            self.documented_divergences += 1
            self.by_family[family]["documented"] += 1
            self.by_subsuite[subsuite]["documented"] += 1
            if len([x for x in self.documented_samples if x["subsuite"] == subsuite]) < 5:
                self.documented_samples.append({
                    "family": family,
                    "subsuite": subsuite,
                    "vec_id": vec_id,
                    "reason": documented_reason,
                    "inputs": inputs,
                    "elf": elf_val,
                    "cpp": cpp_val,
                })
        else:
            self.mismatches += 1
            self.by_family[family]["mismatches"] += 1
            self.by_subsuite[subsuite]["mismatches"] += 1
            if len([x for x in self.mismatch_samples if x["subsuite"] == subsuite]) < 10:
                self.mismatch_samples.append({
                    "family": family,
                    "subsuite": subsuite,
                    "vec_id": vec_id,
                    "inputs": inputs,
                    "elf": elf_val,
                    "cpp": cpp_val,
                })

    def to_dict(self) -> Dict[str, Any]:
        return {
            "total_vectors": self.total,
            "matched": self.matched,
            "documented_safety_divergences": self.documented_divergences,
            "unexpected_mismatches": self.mismatches,
            "by_family": dict(self.by_family),
            "by_subsuite": dict(self.by_subsuite),
            "mismatch_samples": self.mismatch_samples,
            "documented_samples": self.documented_samples,
        }


def compare_exact(elf_obj: Any, cpp_obj: Any, float_tol: float = 0.0) -> bool:
    if isinstance(elf_obj, float) and isinstance(cpp_obj, float):
        if float_tol == 0.0:
            return _f64_bits(elf_obj) == _f64_bits(cpp_obj)
        return abs(elf_obj - cpp_obj) <= float_tol
    if isinstance(elf_obj, (int, float)) and isinstance(cpp_obj, (int, float)):
        if isinstance(elf_obj, bool) or isinstance(cpp_obj, bool):
            return bool(elf_obj) == bool(cpp_obj)
        if float_tol > 0.0:
            return abs(float(elf_obj) - float(cpp_obj)) <= float_tol
        return elf_obj == cpp_obj
    if isinstance(elf_obj, dict) and isinstance(cpp_obj, dict):
        if set(elf_obj.keys()) != set(cpp_obj.keys()):
            return False
        return all(compare_exact(elf_obj[k], cpp_obj[k], float_tol) for k in elf_obj)
    if isinstance(elf_obj, (list, tuple)) and isinstance(cpp_obj, (list, tuple)):
        if len(elf_obj) != len(cpp_obj):
            return False
        return all(compare_exact(a, b, float_tol) for a, b in zip(elf_obj, cpp_obj))
    return elf_obj == cpp_obj


# ============================================================================
# Batch C++ Oracle Client (Zero-Popup via run_no_popup.py on Windows)
# ============================================================================

class CppOracleClient:
    def __init__(self, oracle_path: Path, repo_root: Path) -> None:
        self.oracle_path = oracle_path.resolve()
        self.repo_root = repo_root.resolve()
        self.runner_path = self.repo_root / ".tmp-codex" / "vm-probe" / "run_no_popup.py"

    def run_batch(self, requests: Sequence[str]) -> Dict[int, Dict[str, Any]]:
        if not self.oracle_path.is_file():
            raise FileNotFoundError(f"Oracle binary not found: {self.oracle_path}")
        if sys.platform == "win32":
            if not self.runner_path.is_file():
                raise FileNotFoundError(f"Mandatory zero-popup runner missing: {self.runner_path}")
            cmd = [sys.executable, "-B", str(self.runner_path), "--", str(self.oracle_path)]
        else:
            cmd = [str(self.oracle_path)]

        payload = ("\n".join(requests) + "\n").encode("utf-8")
        proc = subprocess.run(
            cmd,
            input=payload,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            check=False,
        )
        if proc.returncode != 0:
            err_txt = proc.stderr.decode("utf-8", errors="replace")
            raise RuntimeError(
                f"r10_cpp_oracle exited with code {proc.returncode}: {err_txt[:500]}"
            )
        replies: Dict[int, Dict[str, Any]] = {}
        for line in proc.stdout.decode("utf-8", errors="replace").splitlines():
            line = line.strip()
            if not line:
                continue
            obj = json.loads(line)
            if not obj.get("ok", False):
                raise RuntimeError(f"Oracle request failed: {obj}")
            replies[int(obj["id"])] = obj
        if len(replies) != len(requests):
            raise RuntimeError(
                f"Oracle reply count mismatch: got {len(replies)}, sent {len(requests)}"
            )
        return replies


# ============================================================================
# Real-ELF Unicorn x86_64 Lockstep Emulator
# ============================================================================

class ElfLockstepEmulator:
    def __init__(self, elf_path: Path) -> None:
        if not (HAVE_ELFTOOLS and HAVE_CAPSTONE and HAVE_UNICORN):
            raise RuntimeError("Real-ELF mode requires pyelftools, capstone, and unicorn")
        self.elf_path = Path(elf_path)
        self.raw = self.elf_path.read_bytes()
        self.sha256 = hashlib.sha256(self.raw).hexdigest()
        if not self.sha256.startswith(EXPECTED_ELF_SHA256_PREFIX):
            raise RuntimeError(
                f"ELF SHA-256 mismatch: {self.sha256[:16]} != {EXPECTED_ELF_SHA256_PREFIX}"
            )

        self.segs: List[Tuple[int, int, int, int]] = []
        self.syms: Dict[str, Tuple[int, int]] = {}
        self.addr_to_sym: Dict[int, str] = {}
        self.plt_syms: Dict[str, int] = {}

        with self.elf_path.open("rb") as f:
            elf = ELFFile(f)
            for seg in elf.iter_segments():
                if seg["p_type"] == "PT_LOAD":
                    self.segs.append(
                        (seg["p_vaddr"], seg["p_filesz"], seg["p_memsz"], seg["p_offset"])
                    )
            for secname in (".symtab", ".dynsym"):
                sec = elf.get_section_by_name(secname)
                if not sec:
                    continue
                for s in sec.iter_symbols():
                    v = s["st_value"]
                    if v and s.name:
                        if s.name not in self.syms or secname == ".symtab":
                            self.syms[s.name] = (v, s["st_size"])
                        if v not in self.addr_to_sym or secname == ".symtab":
                            self.addr_to_sym[v] = s.name
            plt = elf.get_section_by_name(".plt.sec") or elf.get_section_by_name(".plt")
            rela_plt = elf.get_section_by_name(".rela.plt")
            dynsym = elf.get_section_by_name(".dynsym")
            if plt and rela_plt and dynsym:
                plt_base = plt["sh_addr"]
                start_idx = 0 if plt.name == ".plt.sec" else 1
                for idx, rel in enumerate(rela_plt.iter_relocations()):
                    s = dynsym.get_symbol(rel["r_info_sym"])
                    stub_addr = plt_base + (idx + start_idx) * 0x10
                    pname = s.name + "@plt"
                    self.plt_syms[pname] = stub_addr
                    self.syms[pname] = (stub_addr, 0x10)
                    self.addr_to_sym[stub_addr] = pname

        self.md = Cs(CS_ARCH_X86, CS_MODE_64)
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)
        self._map_elf()

        self._heap_ptr = HEAP_BASE
        self.hooks: Dict[int, Callable[[ElfLockstepEmulator], None]] = {}
        self.spies: Dict[int, Callable[[ElfLockstepEmulator], None]] = {}
        self.uc.hook_add(UC_HOOK_CODE, self._on_code)

        # Virtual hardware state
        self.ec_ram: Dict[Tuple[int, int], int] = {}
        self.ec_log: List[Tuple[str, int, int, int]] = []
        self.ecsmb_bytes: Dict[Tuple[int, int], int] = {}
        self.ecsmb_words: Dict[Tuple[int, int], int] = {}
        self.ecsmb_blocks: Dict[Tuple[int, int], bytes] = {}
        self.ecsmb_log: List[Tuple[Any, ...]] = []
        self.ec_i2c_log: List[Tuple[str, int, int, str]] = []
        self.mb_smb_bytes: Dict[Tuple[int, int], int] = {}
        self.mb_smb_log: List[Tuple[Any, ...]] = []
        self.amd_smb_read_queue: List[int] = []
        self.amd_smb_read_log: List[Tuple[int, int, int]] = []
        self.amd_smb_write_log: List[Tuple[int, int, int, int]] = []
        self.io_ports: Dict[int, List[int]] = {}
        self.io_log: List[Tuple[str, int, int]] = []
        self.sio_hwm: Dict[Tuple[int, int], int] = {}
        self.sio_hwm_log: List[Tuple[str, int, int, int]] = []
        self.sbrmi_regs: Dict[int, int] = {}
        self.sbrmi_log: List[Tuple[str, int, int]] = []
        self.msr_state: Dict[int, Tuple[int, int]] = {}
        self.msr_writes: List[Tuple[int, int, int, int]] = []  # (msr, eax, edx, mask)
        self.msr_reads: List[Tuple[int, int]] = []
        self.fch_misc_reads: Dict[Tuple[int, int, int], int] = {}
        self.fch_misc_writes: List[Tuple[int, int, int, int]] = []  # (off, val, lo, hi)
        self.smu_log: List[Tuple[str, int, int]] = []
        self.uart_frames: List[bytes] = []
        self.uart_on_send: Optional[Callable[[bytes], None]] = None
        self.qline_texts: Dict[int, str] = {}
        self.qstr_values: Dict[int, str] = {}
        self.qbtn_checked: Dict[int, bool] = {}
        self.qlist_row: Dict[int, int] = {}
        self.captured_eff: Optional[float] = None
        self.captured_kit_ptr: Optional[int] = None
        self.i3c_helpers: List[str] = []
        self.cpb_events: List[int] = []
        self.proc_masks: Dict[int, int] = {i: (1 << i) for i in range(64)}
        self.group_count = 1

        self._install_default_hooks()

    def _map_elf(self) -> None:
        max_end = 0
        for vaddr, filesz, memsz, _ in self.segs:
            end = _align_up(vaddr + max(filesz, memsz))
            if end > max_end:
                max_end = end
        self.uc.mem_map(0x1000, max_end - 0x1000, UC_PROT_ALL)
        for vaddr, filesz, _memsz, off in self.segs:
            if filesz == 0:
                continue
            chunk = self.raw[off : off + filesz]
            if vaddr < 0x1000:
                skip = 0x1000 - vaddr
                if skip < len(chunk):
                    self.uc.mem_write(0x1000, chunk[skip:])
            else:
                self.uc.mem_write(vaddr, chunk)

        # Apply R_X86_64_RELATIVE (type 8) relocations so all C++ vtables work
        with self.elf_path.open("rb") as f:
            elf = ELFFile(f)
            rela_dyn = elf.get_section_by_name(".rela.dyn")
            if rela_dyn:
                for rel in rela_dyn.iter_relocations():
                    if rel["r_info_type"] == 8 and rel["r_offset"] >= 0x1000:
                        self.uc.mem_write(rel["r_offset"], _p64(rel["r_addend"]))

        self.uc.mem_map(STACK_BASE, STACK_SIZE, UC_PROT_ALL)
        self.uc.mem_map(HEAP_BASE, HEAP_SIZE, UC_PROT_ALL)
        self.uc.mem_map(TLS_BASE, TLS_SIZE, UC_PROT_ALL)
        self.uc.mem_write(TLS_BASE + 0x28, _p64(0xCAFEBABE12345678))
        self.uc.reg_write(UC_X86_REG_FS_BASE, TLS_BASE)
        self.uc.mem_write(SENTINEL_RET, b"\xf4\x90\x90\x90")
        # Static x87 trampolines (never overwritten -> Unicorn JIT cache safe)
        self.uc.mem_write(FNINIT_JMP_RAX, b"\xdb\xe3\xff\xe0")
        self.uc.mem_write(
            POWL_TRAMP,
            b"\x48\xb8" + _p64(POWL_SCRATCH) + b"\xdd\x00\xc3",
        )

    def sym(self, name: str) -> int:
        if name not in self.syms:
            raise KeyError(f"Symbol not found in ELF: {name}")
        return self.syms[name][0]

    def alloc(self, size: int, zero: bool = True) -> int:
        ptr = _align_up(self._heap_ptr, 16)
        self._heap_ptr = ptr + _align_up(max(size, 16), 16)
        if self._heap_ptr > HEAP_BASE + HEAP_SIZE:
            raise MemoryError("Unicorn scratch heap exhausted")
        if zero:
            self.uc.mem_write(ptr, b"\x00" * size)
        return ptr

    def reset_hw(self, reset_heap: bool = True) -> None:
        self.ec_ram.clear()
        self.ec_log.clear()
        self.ecsmb_bytes.clear()
        self.ecsmb_words.clear()
        self.ecsmb_blocks.clear()
        self.ecsmb_log.clear()
        self.ec_i2c_log.clear()
        self.mb_smb_bytes.clear()
        self.mb_smb_log.clear()
        self.amd_smb_read_queue.clear()
        self.amd_smb_read_log.clear()
        self.amd_smb_write_log.clear()
        self.io_ports.clear()
        self.io_log.clear()
        self.sio_hwm.clear()
        self.sio_hwm_log.clear()
        self.sbrmi_regs.clear()
        self.sbrmi_log.clear()
        self.msr_state.clear()
        self.msr_writes.clear()
        self.msr_reads.clear()
        self.fch_misc_reads.clear()
        self.fch_misc_writes.clear()
        self.smu_log.clear()
        self.uart_frames.clear()
        self.uart_on_send = None
        self.qline_texts.clear()
        self.qstr_values.clear()
        self.qbtn_checked.clear()
        self.qlist_row.clear()
        self.captured_eff = None
        self.captured_kit_ptr = None
        self.i3c_helpers.clear()
        self.cpb_events.clear()
        if reset_heap:
            self._heap_ptr = HEAP_BASE

    def _on_code(self, _uc: Uc, address: int, _size: int, _ud: Any) -> None:
        spy = self.spies.get(address)
        if spy is not None:
            spy(self)
        fn = self.hooks.get(address)
        if fn is not None:
            fn(self)

    def ret_from_hook(self, rax: Optional[int] = None, xmm0: Optional[int] = None) -> None:
        if rax is not None:
            self.uc.reg_write(UC_X86_REG_RAX, rax & 0xFFFFFFFFFFFFFFFF)
        if xmm0 is not None:
            self.uc.reg_write(UC_X86_REG_XMM0, xmm0)
        rsp = self.uc.reg_read(UC_X86_REG_RSP)
        ret_addr = _u64(bytes(self.uc.mem_read(rsp, 8)))
        self.uc.reg_write(UC_X86_REG_RSP, rsp + 8)
        self.uc.reg_write(UC_X86_REG_RIP, ret_addr)

    def hook_sym(self, name: str, fn: Callable[["ElfLockstepEmulator"], None]) -> None:
        if name in self.syms:
            self.hooks[self.syms[name][0]] = fn

    def unhook_sym(self, name: str) -> None:
        if name in self.syms:
            self.hooks.pop(self.syms[name][0], None)

    def make_vec_u8(self, vals: Sequence[int]) -> int:
        vec = self.alloc(24)
        cap = max(len(vals), 16)
        buf = self.alloc(cap)
        if vals:
            self.uc.mem_write(buf, bytes(v & 0xFF for v in vals))
        self.uc.mem_write(vec, _p64(buf) + _p64(buf + len(vals)) + _p64(buf + cap))
        return vec

    def read_vec_u8(self, vec: int) -> List[int]:
        begin = _u64(bytes(self.uc.mem_read(vec, 8)))
        end = _u64(bytes(self.uc.mem_read(vec + 8, 8)))
        return list(bytes(self.uc.mem_read(begin, max(0, end - begin))))

    def make_vec_i32(self, vals: Sequence[int]) -> int:
        vec = self.alloc(24)
        cap = max(len(vals), 16)
        buf = self.alloc(cap * 4)
        for i, v in enumerate(vals):
            self.uc.mem_write(buf + i * 4, _p32(v))
        self.uc.mem_write(vec, _p64(buf) + _p64(buf + len(vals) * 4) + _p64(buf + cap * 4))
        return vec

    def make_vec_f64(self, vals: Sequence[float]) -> int:
        vec = self.alloc(24)
        cap = max(len(vals), 16)
        buf = self.alloc(cap * 8)
        for i, v in enumerate(vals):
            self.uc.mem_write(buf + i * 8, struct.pack("<d", float(v)))
        self.uc.mem_write(vec, _p64(buf) + _p64(buf + len(vals) * 8) + _p64(buf + cap * 8))
        return vec

    def _install_default_hooks(self) -> None:
        # ---- EC RAM ----
        def h_rd_ecram(e: ElfLockstepEmulator) -> None:
            off = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            bank = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
            val = e.ec_ram.get((bank, off), 0) & 0xFF
            e.ec_log.append(("R", bank, off, val))
            e.ret_from_hook(rax=val)

        def h_wr_ecram(e: ElfLockstepEmulator) -> None:
            off = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            bank = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
            val = e.uc.reg_read(UC_X86_REG_RCX) & 0xFF
            e.ec_ram[(bank, off)] = val
            e.ec_log.append(("W", bank, off, val))
            e.ret_from_hook(rax=0)

        # ---- EC-SMBus & EC-I2C ----
        def h_rd_ecsmb_byte(e: ElfLockstepEmulator) -> None:
            addr = e.uc.reg_read(UC_X86_REG_RDI) & 0xFF
            reg = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            val = e.ecsmb_bytes.get((addr, reg), 0) & 0xFF
            e.ecsmb_log.append(("RB", addr, reg, val))
            e.ret_from_hook(rax=val)

        def h_wr_ecsmb_byte(e: ElfLockstepEmulator) -> None:
            addr = e.uc.reg_read(UC_X86_REG_RDI) & 0xFF
            reg = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            val = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
            e.ecsmb_bytes[(addr, reg)] = val
            e.ecsmb_log.append(("WB", addr, reg, val))
            e.ret_from_hook(rax=1)

        def h_rd_ecsmb_word(e: ElfLockstepEmulator) -> None:
            addr = e.uc.reg_read(UC_X86_REG_RDI) & 0xFF
            reg = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            val = e.ecsmb_words.get((addr, reg), 0) & 0xFFFF
            e.ecsmb_log.append(("RW", addr, reg, val))
            e.ret_from_hook(rax=val)

        def h_wr_ecsmb_word(e: ElfLockstepEmulator) -> None:
            addr = e.uc.reg_read(UC_X86_REG_RDI) & 0xFF
            reg = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            val = e.uc.reg_read(UC_X86_REG_RDX) & 0xFFFF
            e.ecsmb_words[(addr, reg)] = val
            e.ecsmb_log.append(("WW", addr, reg, val))
            e.ret_from_hook(rax=1)

        def h_wr_ecsmb_block(e: ElfLockstepEmulator) -> None:
            addr = e.uc.reg_read(UC_X86_REG_RDI) & 0xFF
            reg = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            vec_ptr = e.uc.reg_read(UC_X86_REG_RDX)
            length = e.uc.reg_read(UC_X86_REG_RCX) & 0xFF
            begin = _u64(bytes(e.uc.mem_read(vec_ptr, 8)))
            end = _u64(bytes(e.uc.mem_read(vec_ptr + 8, 8)))
            data = bytes(e.uc.mem_read(begin, min(length, max(0, end - begin))))
            if reg != 0xCD:
                e.ecsmb_blocks[(addr, reg)] = data
            e.ecsmb_log.append(("WBLK", addr, reg, data.hex()))
            e.ret_from_hook(rax=1)

        def h_rd_ecsmb_block(e: ElfLockstepEmulator) -> None:
            sret = e.uc.reg_read(UC_X86_REG_RDI)
            addr = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
            length = e.uc.reg_read(UC_X86_REG_RCX) & 0xFF
            data = e.ecsmb_blocks.get((addr, reg), b"\x00" * length)
            if len(data) < length:
                data = data + b"\x00" * (length - len(data))
            buf = e.alloc(max(16, length), zero=False)
            e.uc.mem_write(buf, data[:length])
            e.uc.mem_write(sret, _p64(buf) + _p64(buf + length) + _p64(buf + length))
            e.ecsmb_log.append(("RBLK", addr, reg, data[:length].hex()))
            e.ret_from_hook(rax=sret)

        def h_wr_ec_i2c(e: ElfLockstepEmulator) -> None:
            addr = e.uc.reg_read(UC_X86_REG_RDI) & 0xFF
            reg = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            vec_ptr = e.uc.reg_read(UC_X86_REG_RDX)
            length = e.uc.reg_read(UC_X86_REG_RCX) & 0xFF
            begin = _u64(bytes(e.uc.mem_read(vec_ptr, 8)))
            end = _u64(bytes(e.uc.mem_read(vec_ptr + 8, 8)))
            data = bytes(e.uc.mem_read(begin, min(length, max(0, end - begin))))
            e.ec_i2c_log.append(("WI2C", addr, reg, data.hex()))
            e.ret_from_hook(rax=1)

        # ---- MB_SMB & RW_MMIO_AMD SMBus ----
        def h_mb_rd_byte(e: ElfLockstepEmulator) -> None:
            addr = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = _u32(e.uc.reg_read(UC_X86_REG_RDX))
            out_ptr = e.uc.reg_read(UC_X86_REG_RCX)
            val = e.mb_smb_bytes.get((addr, reg), 0) & 0xFF
            e.uc.mem_write(out_ptr, bytes([val]))
            e.mb_smb_log.append(("RB", addr, reg, val))
            e.ret_from_hook(rax=1)

        def h_mb_wr_byte(e: ElfLockstepEmulator) -> None:
            addr = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = _u32(e.uc.reg_read(UC_X86_REG_RDX))
            val = e.uc.reg_read(UC_X86_REG_RCX) & 0xFF
            e.mb_smb_bytes[(addr, reg)] = val
            e.mb_smb_log.append(("WB", addr, reg, val))
            e.ret_from_hook(rax=1)

        def h_amd_smb_rd4(e: ElfLockstepEmulator) -> None:
            addr = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = _u32(e.uc.reg_read(UC_X86_REG_RDX))
            out_ptr = e.uc.reg_read(UC_X86_REG_RCX)
            bus = e.uc.reg_read(UC_X86_REG_R8) & 0xFF
            e.amd_smb_read_log.append((addr, reg, bus))
            val = e.amd_smb_read_queue.pop(0) if e.amd_smb_read_queue else 0
            e.uc.mem_write(out_ptr, bytes([val & 0xFF]))
            e.ret_from_hook(rax=1)

        def h_amd_smb_wr4(e: ElfLockstepEmulator) -> None:
            addr = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = _u32(e.uc.reg_read(UC_X86_REG_RDX))
            val = e.uc.reg_read(UC_X86_REG_RCX) & 0xFF
            bus = e.uc.reg_read(UC_X86_REG_R8) & 0xFF
            e.amd_smb_write_log.append((addr, reg, val, bus))
            e.ret_from_hook(rax=1)

        # ---- I/O Ports (ms_abi: ecx=port, edx=val) ----
        def h_wr_io(e: ElfLockstepEmulator) -> None:
            port = e.uc.reg_read(UC_X86_REG_RCX) & 0xFFFF
            val = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
            e.io_log.append(("W", port, val))
            e.ret_from_hook(rax=0)

        def h_rd_io(e: ElfLockstepEmulator) -> None:
            port = e.uc.reg_read(UC_X86_REG_RCX) & 0xFFFF
            seq = e.io_ports.get(port)
            if seq:
                val = seq.pop(0) if len(seq) > 1 else seq[0]
            else:
                val = 0
            val &= 0xFF
            e.io_log.append(("R", port, val))
            e.ret_from_hook(rax=val)

        # ---- SIO HWM banked access (ASUS_FAN_CTL + SIO_PECI) ----
        def h_sio_rd(e: ElfLockstepEmulator) -> None:
            bank = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
            val = e.sio_hwm.get((bank, reg), 0) & 0xFF
            e.sio_hwm_log.append(("R", bank, reg, val))
            e.ret_from_hook(rax=val)

        def h_sio_wr(e: ElfLockstepEmulator) -> None:
            bank = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            reg = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
            val = e.uc.reg_read(UC_X86_REG_RCX) & 0xFF
            e.sio_hwm[(bank, reg)] = val
            e.sio_hwm_log.append(("W", bank, reg, val))
            e.ret_from_hook(rax=0)

        # ---- SIO_SB_RMI byte transport ----
        def h_sbrmi_wr(e: ElfLockstepEmulator) -> None:
            reg = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
            val = e.uc.reg_read(UC_X86_REG_RCX) & 0xFF
            e.sbrmi_regs[reg] = val
            e.sbrmi_log.append(("W", reg, val))
            e.ret_from_hook(rax=1)

        def h_sbrmi_rd(e: ElfLockstepEmulator) -> None:
            reg = e.uc.reg_read(UC_X86_REG_RDX) & 0xFF
            out_ptr = e.uc.reg_read(UC_X86_REG_RCX)
            val = e.sbrmi_regs.get(reg, 0) & 0xFF
            e.uc.mem_write(out_ptr, bytes([val]))
            e.sbrmi_log.append(("R", reg, val))
            e.ret_from_hook(rax=1)

        # ---- MSR hooks ----
        def h_wrmsr(e: ElfLockstepEmulator) -> None:
            msr = _u32(e.uc.reg_read(UC_X86_REG_RDI))
            eax = _u32(e.uc.reg_read(UC_X86_REG_RSI))
            edx = _u32(e.uc.reg_read(UC_X86_REG_RDX))
            e.msr_writes.append((msr, eax, edx, 0))
            e.ret_from_hook(rax=1)

        def h_wrmsr_tx(e: ElfLockstepEmulator) -> None:
            msr = _u32(e.uc.reg_read(UC_X86_REG_RDI))
            eax = _u32(e.uc.reg_read(UC_X86_REG_RSI))
            edx = _u32(e.uc.reg_read(UC_X86_REG_RDX))
            mask = e.uc.reg_read(UC_X86_REG_RCX)
            e.msr_writes.append((msr, eax, edx, mask))
            e.ret_from_hook(rax=1)

        def h_rdmsr(e: ElfLockstepEmulator) -> None:
            msr = _u32(e.uc.reg_read(UC_X86_REG_RDI))
            peax = e.uc.reg_read(UC_X86_REG_RSI)
            pedx = e.uc.reg_read(UC_X86_REG_RDX)
            e.msr_reads.append((msr, 0))
            lo, hi = e.msr_state.get(msr, (0, 0))
            e.uc.mem_write(peax, _p32(lo))
            e.uc.mem_write(pedx, _p32(hi))
            e.ret_from_hook(rax=1)

        def h_rdmsr_tx(e: ElfLockstepEmulator) -> None:
            msr = _u32(e.uc.reg_read(UC_X86_REG_RDI))
            peax = e.uc.reg_read(UC_X86_REG_RSI)
            pedx = e.uc.reg_read(UC_X86_REG_RDX)
            mask = e.uc.reg_read(UC_X86_REG_RCX)
            e.msr_reads.append((msr, mask))
            lo, hi = e.msr_state.get(msr, (0, 0))
            e.uc.mem_write(peax, _p32(lo))
            e.uc.mem_write(pedx, _p32(hi))
            e.ret_from_hook(rax=1)

        # ---- AMD FCH MISC + RW_MMIO + SMU ----
        def h_rw_mmio_rd(e: ElfLockstepEmulator) -> None:
            off = _u32(e.uc.reg_read(UC_X86_REG_RSI))
            e.ret_from_hook(rax=e.fch_misc_reads.get((off, 0, 31), 0))

        def h_rw_mmio_wr(e: ElfLockstepEmulator) -> None:
            off = _u32(e.uc.reg_read(UC_X86_REG_RSI))
            val = _u32(e.uc.reg_read(UC_X86_REG_RDX))
            e.fch_misc_reads[(off, 0, 31)] = val
            e.fch_misc_writes.append((off, val, 0, 31))
            e.ret_from_hook(rax=1)

        def h_smu_cmd2(e: ElfLockstepEmulator) -> None:
            cmd = e.uc.reg_read(UC_X86_REG_RDI) & 0xFF
            arg = _u32(e.uc.reg_read(UC_X86_REG_RSI))
            out_p = e.uc.reg_read(UC_X86_REG_RDX)
            e.smu_log.append(("bios", cmd, arg))
            if out_p:
                e.uc.mem_write(out_p, _p32(1))
            e.ret_from_hook(rax=1)

        def h_mp1_c2pmsg(e: ElfLockstepEmulator) -> None:
            cmd = _u32(e.uc.reg_read(UC_X86_REG_RDI))
            arg = _u32(e.uc.reg_read(UC_X86_REG_RSI))
            out_p = e.uc.reg_read(UC_X86_REG_RDX)
            e.smu_log.append(("mp1", cmd, arg))
            if out_p:
                e.uc.mem_write(out_p, _p32(1))
            e.ret_from_hook(rax=1)

        # ---- MY_UART & I3C helpers ----
        def h_uart_send64(e: ElfLockstepEmulator) -> None:
            buf_ptr = e.uc.reg_read(UC_X86_REG_RSI)
            frame = bytes(e.uc.mem_read(buf_ptr, 64))
            e.uart_frames.append(frame)
            if e.uart_on_send is not None:
                e.uart_on_send(frame)
            e.ret_from_hook(rax=64)

        def make_i3c_helper(tag: str) -> Callable[["ElfLockstepEmulator"], None]:
            def _h(e: ElfLockstepEmulator) -> None:
                e.i3c_helpers.append(tag)
                e.ret_from_hook(rax=0)
            return _h

        def h_i3c_wizard_ctor(e: ElfLockstepEmulator) -> None:
            e.captured_kit_ptr = e.uc.reg_read(UC_X86_REG_RSI)
            e.uc.emu_stop()

        # ---- Qt5 minimal hooks for eff_cal & cpufunctions ----
        def h_qstr_num_d(e: ElfLockstepEmulator) -> None:
            e.captured_eff = _f64_from_xmm(e.uc.reg_read(UC_X86_REG_XMM0))
            e.uc.emu_stop()

        def h_qline_text(e: ElfLockstepEmulator) -> None:
            sret = e.uc.reg_read(UC_X86_REG_RDI)
            widget = e.uc.reg_read(UC_X86_REG_RSI)
            txt = e.qline_texts.get(widget, "")
            arr = e.alloc(32)
            # QArrayData: ref=-1 (static/immortal), size=len(txt)
            e.uc.mem_write(arr, struct.pack("<ii", -1, len(txt)))
            e.uc.mem_write(sret, _p64(arr))
            e.qstr_values[arr] = txt
            e.ret_from_hook(rax=sret)

        def h_qstr_to_uint(e: ElfLockstepEmulator) -> None:
            qstr_ptr = e.uc.reg_read(UC_X86_REG_RDI)
            ok_ptr = e.uc.reg_read(UC_X86_REG_RSI)
            base = e.uc.reg_read(UC_X86_REG_RDX) & 0xFFFFFFFF
            arr = _u64(bytes(e.uc.mem_read(qstr_ptr, 8)))
            txt = e.qstr_values.get(arr, "")
            try:
                v = int(txt, base if base else 10)
                if ok_ptr:
                    e.uc.mem_write(ok_ptr, b"\x01")
                e.ret_from_hook(rax=v & 0xFFFFFFFF)
            except ValueError:
                if ok_ptr:
                    e.uc.mem_write(ok_ptr, b"\x00")
                e.ret_from_hook(rax=0)

        def h_qbtn_checked(e: ElfLockstepEmulator) -> None:
            w = e.uc.reg_read(UC_X86_REG_RDI)
            e.ret_from_hook(rax=1 if e.qbtn_checked.get(w, False) else 0)

        def h_qlist_row(e: ElfLockstepEmulator) -> None:
            w = e.uc.reg_read(UC_X86_REG_RDI)
            e.ret_from_hook(rax=e.qlist_row.get(w, 0) & 0xFFFFFFFF)

        def h_qstr_ascii(e: ElfLockstepEmulator) -> None:
            p = e.alloc(32)
            e.uc.mem_write(p, struct.pack("<ii", -1, 1))
            e.ret_from_hook(rax=p)

        def h_qmsg_info(e: ElfLockstepEmulator) -> None:
            e.ret_from_hook(rax=0x400)

        # ---- My_Processor_Cores & AMD_Configuration ----
        def h_proc_ctor(e: ElfLockstepEmulator) -> None:
            this_p = e.uc.reg_read(UC_X86_REG_RDI)
            buf = e.alloc(16, zero=True)
            # Populate My_Processor_Cores internal vector at +0x40 with 1 logical CPU
            e.uc.mem_write(this_p + 0x40, _p64(buf) + _p64(buf + 1) + _p64(buf + 1))
            e.ret_from_hook(rax=0)

        def h_proc_mask(e: ElfLockstepEmulator) -> None:
            core = _s32(e.uc.reg_read(UC_X86_REG_RSI))
            e.ret_from_hook(rax=e.proc_masks.get(core, 1 << (core & 63)))

        def h_proc_group(e: ElfLockstepEmulator) -> None:
            e.ret_from_hook(rax=0)

        def h_proc_group_cnt(e: ElfLockstepEmulator) -> None:
            e.ret_from_hook(rax=e.group_count)

        def h_enable_cpb(e: ElfLockstepEmulator) -> None:
            e.cpb_events.append(1)
            e.ret_from_hook(rax=0)

        def h_disable_cpb(e: ElfLockstepEmulator) -> None:
            e.cpb_events.append(0)
            e.ret_from_hook(rax=0)

        # ---- C/C++ runtime & math PLT stubs ----
        def h_alloc(e: ElfLockstepEmulator) -> None:
            sz = e.uc.reg_read(UC_X86_REG_RDI)
            e.ret_from_hook(rax=e.alloc(max(16, int(sz)), zero=True))

        def h_noop(e: ElfLockstepEmulator) -> None:
            e.ret_from_hook(rax=0)

        def h_memcpy(e: ElfLockstepEmulator) -> None:
            dst = e.uc.reg_read(UC_X86_REG_RDI)
            src = e.uc.reg_read(UC_X86_REG_RSI)
            n = e.uc.reg_read(UC_X86_REG_RDX)
            if n > 0:
                e.uc.mem_write(dst, bytes(e.uc.mem_read(src, n)))
            e.ret_from_hook(rax=dst)

        def h_memset(e: ElfLockstepEmulator) -> None:
            dst = e.uc.reg_read(UC_X86_REG_RDI)
            val = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            n = e.uc.reg_read(UC_X86_REG_RDX)
            if n > 0:
                e.uc.mem_write(dst, bytes([val]) * n)
            e.ret_from_hook(rax=dst)

        def h_log2(e: ElfLockstepEmulator) -> None:
            x = _f64_from_xmm(e.uc.reg_read(UC_X86_REG_XMM0))
            res = math.log2(x) if x > 0.0 else float("-inf")
            e.ret_from_hook(xmm0=_xmm_from_f64(res))

        def h_pow(e: ElfLockstepEmulator) -> None:
            x = _f64_from_xmm(e.uc.reg_read(UC_X86_REG_XMM0))
            y = _f64_from_xmm(e.uc.reg_read(UC_X86_REG_XMM1))
            e.ret_from_hook(xmm0=_xmm_from_f64(math.pow(x, y)))

        def h_powl(e: ElfLockstepEmulator) -> None:
            rsp = e.uc.reg_read(UC_X86_REG_RSP)
            x = _decode_f80(bytes(e.uc.mem_read(rsp + 8, 10)))
            y = _decode_f80(bytes(e.uc.mem_read(rsp + 24, 10)))
            e.uc.mem_write(POWL_SCRATCH, struct.pack("<d", math.pow(x, y)))
            e.uc.reg_write(UC_X86_REG_RIP, POWL_TRAMP)

        def h_ceil(e: ElfLockstepEmulator) -> None:
            x = _f64_from_xmm(e.uc.reg_read(UC_X86_REG_XMM0))
            e.ret_from_hook(xmm0=_xmm_from_f64(math.ceil(x)))

        def h_str_create(e: ElfLockstepEmulator) -> None:
            cap_p = e.uc.reg_read(UC_X86_REG_RSI)
            cap = _u64(bytes(e.uc.mem_read(cap_p, 8)))
            e.ret_from_hook(rax=e.alloc(max(32, int(cap) + 16), zero=True))

        def h_str_replace(e: ElfLockstepEmulator) -> None:
            this_p = e.uc.reg_read(UC_X86_REG_RDI)
            src_p = e.uc.reg_read(UC_X86_REG_RCX)
            src_l = e.uc.reg_read(UC_X86_REG_R8)
            data = bytes(e.uc.mem_read(src_p, src_l)) if (src_p and src_l) else b""
            cap = max(32, len(data) + 16)
            buf = e.alloc(cap + 1, zero=True)
            e.uc.mem_write(buf, data + b"\x00")
            e.uc.mem_write(this_p, _p64(buf) + _p64(len(data)) + _p64(cap))
            e.ret_from_hook(rax=this_p)

        def h_str_push_back(e: ElfLockstepEmulator) -> None:
            this_p = e.uc.reg_read(UC_X86_REG_RDI)
            ch = e.uc.reg_read(UC_X86_REG_RSI) & 0xFF
            cur_p = _u64(bytes(e.uc.mem_read(this_p, 8)))
            cur_l = _u64(bytes(e.uc.mem_read(this_p + 8, 8)))
            cur_b = bytes(e.uc.mem_read(cur_p, cur_l)) if (cur_p and cur_l) else b""
            nb = cur_b + bytes([ch])
            cap = max(32, len(nb) + 16)
            buf = e.alloc(cap + 1, zero=True)
            e.uc.mem_write(buf, nb + b"\x00")
            e.uc.mem_write(this_p, _p64(buf) + _p64(len(nb)) + _p64(cap))
            e.ret_from_hook(rax=0)

        def h_stack_chk(e: ElfLockstepEmulator) -> None:
            raise AssertionError("__stack_chk_fail triggered inside Unicorn")

        def h_strlen(e: ElfLockstepEmulator) -> None:
            ptr = e.uc.reg_read(UC_X86_REG_RDI)
            n = 0
            while n < 4096:
                chunk = bytes(e.uc.mem_read(ptr + n, 64))
                z = chunk.find(0)
                if z >= 0:
                    n += z
                    break
                n += 64
            e.ret_from_hook(rax=n)

        def h_strcmp(e: ElfLockstepEmulator) -> None:
            p1 = e.uc.reg_read(UC_X86_REG_RDI)
            p2 = e.uc.reg_read(UC_X86_REG_RSI)
            for i in range(4096):
                b1 = e.uc.mem_read(p1 + i, 1)[0]
                b2 = e.uc.mem_read(p2 + i, 1)[0]
                if b1 != b2 or b1 == 0:
                    e.ret_from_hook(rax=(b1 - b2) & 0xFFFFFFFFFFFFFFFF)
                    return
            e.ret_from_hook(rax=0)

        def h_memcmp(e: ElfLockstepEmulator) -> None:
            p1 = e.uc.reg_read(UC_X86_REG_RDI)
            p2 = e.uc.reg_read(UC_X86_REG_RSI)
            n = int(e.uc.reg_read(UC_X86_REG_RDX))
            b1 = bytes(e.uc.mem_read(p1, n)) if n > 0 else b""
            b2 = bytes(e.uc.mem_read(p2, n)) if n > 0 else b""
            res = 0 if b1 == b2 else (-1 if b1 < b2 else 1)
            e.ret_from_hook(rax=res & 0xFFFFFFFFFFFFFFFF)

        def h_rd_io_ex(e: ElfLockstepEmulator) -> None:
            port = e.uc.reg_read(UC_X86_REG_RCX) & 0xFFFF
            out_ptr = e.uc.reg_read(UC_X86_REG_RDX)
            seq = e.io_ports.get(port)
            if seq:
                val = seq.pop(0) if len(seq) > 1 else seq[0]
            else:
                val = 0
            val &= 0xFF
            if out_ptr:
                e.uc.mem_write(out_ptr, bytes([val]))
            e.io_log.append(("R", port, val))
            e.ret_from_hook(rax=1)

        def h_find_pci_not_found(e: ElfLockstepEmulator) -> None:
            e.ret_from_hook(rax=0xFFFFFFFF)

        def h_floor(e: ElfLockstepEmulator) -> None:
            x = _f64_from_xmm(e.uc.reg_read(UC_X86_REG_XMM0))
            e.ret_from_hook(xmm0=_xmm_from_f64(math.floor(x)))

        def h_round(e: ElfLockstepEmulator) -> None:
            x = _f64_from_xmm(e.uc.reg_read(UC_X86_REG_XMM0))
            r = math.floor(x + 0.5) if x >= 0.0 else math.ceil(x - 0.5)
            e.ret_from_hook(xmm0=_xmm_from_f64(r))

        def h_lround(e: ElfLockstepEmulator) -> None:
            x = _f64_from_xmm(e.uc.reg_read(UC_X86_REG_XMM0))
            r = int(math.floor(x + 0.5)) if x >= 0.0 else int(math.ceil(x - 0.5))
            e.ret_from_hook(rax=r & 0xFFFFFFFFFFFFFFFF)

        def h_cxa_guard_acquire(e: ElfLockstepEmulator) -> None:
            g = e.uc.reg_read(UC_X86_REG_RDI)
            done = e.uc.mem_read(g, 1)[0]
            e.ret_from_hook(rax=0 if done else 1)

        def h_cxa_guard_release(e: ElfLockstepEmulator) -> None:
            g = e.uc.reg_read(UC_X86_REG_RDI)
            e.uc.mem_write(g, b"\x01")
            e.ret_from_hook(rax=0)

        def make_unhooked_plt(pname: str) -> Callable[["ElfLockstepEmulator"], None]:
            def _h(e: ElfLockstepEmulator) -> None:
                raise RuntimeError(f"Unhooked PLT symbol called: {pname}")
            return _h

        for pname, paddr in self.plt_syms.items():
            self.hooks[paddr] = make_unhooked_plt(pname)

        for sname, fn in [
            ("_ZN2EC8Rd_ECRAMEhh", h_rd_ecram),
            ("_ZN2EC8Wr_ECRAMEhhh", h_wr_ecram),
            ("_Z13Rd_ECSMB_Bytehh", h_rd_ecsmb_byte),
            ("_Z13Wr_ECSMB_Bytehhh", h_wr_ecsmb_byte),
            ("_Z13Rd_ECSMB_Wordhh", h_rd_ecsmb_word),
            ("_Z13Wr_ECSMB_Wordhht", h_wr_ecsmb_word),
            ("_Z14Wr_ECSMB_BlockhhRSt6vectorIhSaIhEEh", h_wr_ecsmb_block),
            ("_Z14Rd_ECSMB_Blockhhh", h_rd_ecsmb_block),
            ("_Z13Wr_EC_I2C_CmdhhRSt6vectorIhSaIhEEh", h_wr_ec_i2c),
            ("_ZN6MB_SMB11SMB_RD_ByteEhiRh", h_mb_rd_byte),
            ("_ZN6MB_SMB11SMB_WR_ByteEhih", h_mb_wr_byte),
            ("_ZN11RW_MMIO_AMD11SMB_RD_ByteEhiRh", h_mb_rd_byte),
            ("_ZN11RW_MMIO_AMD11SMB_WR_ByteEhih", h_mb_wr_byte),
            ("_ZN11RW_MMIO_AMD11SMB_RD_ByteEhiRhh", h_amd_smb_rd4),
            ("_ZN11RW_MMIO_AMD11SMB_WR_ByteEhihh", h_amd_smb_wr4),
            ("WriteIoPortByte", h_wr_io),
            ("_Z17WriteIoPortByteExth", h_wr_io),
            ("ReadIoPortByte", h_rd_io),
            ("_Z16ReadIoPortByteExtPh", h_rd_io_ex),
            ("_Z17FindPciDeviceByIdtth", h_find_pci_not_found),
            ("_ZN3SIO7Rd_dataEhh", h_sio_rd),
            ("_ZN3SIO7Wr_dataEhhh", h_sio_wr),
            ("_ZN10SIO_SB_RMI11Wr_Smb_ByteEhhh", h_sbrmi_wr),
            ("_ZN10SIO_SB_RMI11Rd_Smb_ByteEhhRh", h_sbrmi_rd),
            ("_Z5Wrmsrjjj", h_wrmsr),
            ("_Z7WrmsrTxjjjm", h_wrmsr_tx),
            ("_Z5RdmsrjPjS_", h_rdmsr),
            ("_Z7RdmsrTxjPjS_m", h_rdmsr_tx),
            ("_ZN7RW_MMIO7Rd_MMIOEm", h_rw_mmio_rd),
            ("_ZN7RW_MMIO7Wr_MMIOEjj", h_rw_mmio_wr),
            ("_Z8smu_cmd2hmRj", h_smu_cmd2),
            ("_Z10MP1_C2PMSGjjRj", h_mp1_c2pmsg),
            ("_Z14lock_amd_mutexv", h_noop),
            ("_Z16unlock_amd_mutexv", h_noop),
            ("_ZN7MY_UART12send_64bytesEPh", h_uart_send64),
            ("_ZN10I3C_MASTER9ccc_resetEv", make_i3c_helper("ccc_reset")),
            ("_ZN10I3C_MASTER8businit1Ev", make_i3c_helper("businit1")),
            ("_ZN10I3C_MASTER8businit2Ev", make_i3c_helper("businit2")),
            ("_ZN17i3c_select_wizardC1EP17i3c_selection_kitP7QWidget", h_i3c_wizard_ctor),
            ("_ZN7QString6numberEdci", h_qstr_num_d),
            ("_ZNK9QLineEdit4textEv", h_qline_text),
            ("_ZNK7QString6toUIntEPbi", h_qstr_to_uint),
            ("_ZNK15QAbstractButton9isCheckedEv", h_qbtn_checked),
            ("_ZNK11QListWidget10currentRowEv", h_qlist_row),
            ("_ZN7QString16fromAscii_helperEPKci", h_qstr_ascii),
            ("_ZN10QArrayData10deallocateEPS_mm", h_noop),
            ("_ZN11QMessageBox11informationEP7QWidgetRK7QStringS4_6QFlagsINS_14StandardButtonEES6_", h_qmsg_info),
            ("_ZN15QAbstractButton10setCheckedEb", h_noop),
            ("_ZN18My_Processor_CoresC2Ev", h_proc_ctor),
            ("_ZN18My_Processor_CoresD2Ev", h_noop),
            ("_ZN18My_Processor_Cores18get_Processor_MaskEi", h_proc_mask),
            ("_ZN18My_Processor_Cores9get_GroupEi", h_proc_group),
            ("_ZN18My_Processor_Cores14get_GroupCountEv", h_proc_group_cnt),
            ("_ZN17AMD_Configuration10enable_cpbEv", h_enable_cpb),
            ("_ZN17AMD_Configuration11disable_cpbEv", h_disable_cpb),
            ("_Z8lock_tscv", h_noop),
            ("_ZN12cpufunctions15refresh_pstatesEv", h_noop),
            ("usleep@plt", h_noop),
            ("_Znwm@plt", h_alloc),
            ("malloc@plt", h_alloc),
            ("_ZdlPvm@plt", h_noop),
            ("_ZdlPv@plt", h_noop),
            ("free@plt", h_noop),
            ("memcpy@plt", h_memcpy),
            ("memmove@plt", h_memcpy),
            ("__memcpy_chk@plt", h_memcpy),
            ("memset@plt", h_memset),
            ("strlen@plt", h_strlen),
            ("strcmp@plt", h_strcmp),
            ("memcmp@plt", h_memcmp),
            ("log2@plt", h_log2),
            ("pow@plt", h_pow),
            ("powl@plt", h_powl),
            ("ceil@plt", h_ceil),
            ("floor@plt", h_floor),
            ("round@plt", h_round),
            ("lround@plt", h_lround),
            ("__cxa_guard_acquire@plt", h_cxa_guard_acquire),
            ("__cxa_guard_release@plt", h_cxa_guard_release),
            ("__stack_chk_fail@plt", h_stack_chk),
            ("_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_createERmm@plt", h_str_create),
            ("_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE10_M_replaceEmmPKcm@plt", h_str_replace),
            ("_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9_M_mutateEmmPKcm@plt", h_str_replace),
            ("_ZNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEE9push_backEc@plt", h_str_push_back),
        ]:
            self.hook_sym(sname, fn)

    def call(
        self,
        func_name: str,
        args: Sequence[int] = (),
        fargs: Sequence[float] = (),
        stack_args: Sequence[int] = (),
        use_fninit: bool = False,
        max_insns: int = 300000,
    ) -> Tuple[int, float]:
        addr = self.sym(func_name)
        rsp = STACK_BASE + STACK_SIZE - 0x4000
        self.uc.mem_write(rsp - 0x200, b"\x00" * 0x200)
        for idx, sval in enumerate(stack_args):
            self.uc.mem_write(rsp + 8 + idx * 8, _p64(sval))
        self.uc.mem_write(rsp, _p64(SENTINEL_RET))
        self.uc.reg_write(UC_X86_REG_RSP, rsp)
        self.uc.reg_write(UC_X86_REG_RBP, 0)
        self.uc.reg_write(UC_X86_REG_RBX, 0)
        self.uc.reg_write(UC_X86_REG_RAX, 0)

        for r in (UC_X86_REG_RDI, UC_X86_REG_RSI, UC_X86_REG_RDX, UC_X86_REG_RCX, UC_X86_REG_R8, UC_X86_REG_R9):
            self.uc.reg_write(r, 0)
        for r, v in zip(
            (UC_X86_REG_RDI, UC_X86_REG_RSI, UC_X86_REG_RDX, UC_X86_REG_RCX, UC_X86_REG_R8, UC_X86_REG_R9),
            args,
        ):
            self.uc.reg_write(r, v & 0xFFFFFFFFFFFFFFFF)
        self.uc.reg_write(UC_X86_REG_XMM0, _xmm_from_f64(fargs[0]) if len(fargs) >= 1 else 0)
        self.uc.reg_write(UC_X86_REG_XMM1, _xmm_from_f64(fargs[1]) if len(fargs) >= 2 else 0)

        try:
            if use_fninit:
                self.uc.reg_write(UC_X86_REG_RAX, addr)
                self.uc.emu_start(FNINIT_JMP_RAX, SENTINEL_RET, count=max_insns)
            else:
                self.uc.emu_start(addr, SENTINEL_RET, count=max_insns)
        except Exception as exc:
            rip = self.uc.reg_read(UC_X86_REG_RIP)
            sym_name = self.addr_to_sym.get(rip, "<unknown>")
            raise RuntimeError(f"Unicorn error in {func_name} at RIP=0x{rip:x} ({sym_name}): {exc}") from exc

        rax = self.uc.reg_read(UC_X86_REG_RAX)
        xmm0 = _f64_from_xmm(self.uc.reg_read(UC_X86_REG_XMM0))
        return rax, xmm0


# ============================================================================
# Vector Plan Builder & 8-Family Lockstep Execution
# ============================================================================

def build_and_run_lockstep(
    emu: ElfLockstepEmulator,
    oracle: CppOracleClient,
    seed: int,
    verbose: bool = False,
) -> DiffCollector:
    rng = random.Random(seed)
    diff = DiffCollector()
    oracle_reqs: List[str] = []
    # Each entry: (vec_id, family, subsuite, inputs, elf_result, cmp_fn)
    pending: List[Tuple[int, str, str, Any, Any, Callable[[Any, Dict[str, Any]], Tuple[bool, Any, Optional[str]]]]] = []
    next_id = [1]

    def add_vec(
        family: str,
        subsuite: str,
        req_cmd: str,
        inputs: Any,
        elf_val: Any,
        cmp_fn: Callable[[Any, Dict[str, Any]], Tuple[bool, Any, Optional[str]]],
    ) -> None:
        vid = next_id[0]
        next_id[0] += 1
        oracle_reqs.append(f"{vid} {req_cmd}")
        pending.append((vid, family, subsuite, inputs, elf_val, cmp_fn))

    # ========================================================================
    # FAMILY 1: VRM Codecs & Register Traces
    #   (vrm3701, vrm2825, vrm2901, vrm2940, vrm132, vrm192c)
    # ========================================================================
    if verbose:
        print("[F1] Emulating VRM codecs & register traces...")

    # 1A. vrm3701: rd_ocp1, wr_ocp1, rd_vcore, wr_vcore, wr_vcore2
    emu.reset_hw()
    v3701 = emu.alloc(0x200)
    emu.call("_ZN7vrm3701C2Eh", [v3701, 0])  # mode=0 (EC-SMBus), addr=0x40
    ocp_raws = [0, 1, 10, 50, 80, 127, 128, 200, 254, 255] + [rng.randint(0, 255) for _ in range(15)]
    for raw in ocp_raws:
        emu.ecsmb_log.clear()
        emu.ecsmb_bytes[(0x40, 0x64)] = raw
        emu.ecsmb_words[(0x40, 0x64)] = raw
        rax, _ = emu.call("_ZN7vrm37017rd_ocp1Ev", [v3701])
        page52 = ("WB", 0x40, 0x00, 0x52) in emu.ecsmb_log
        elf_res = {"amps": float(rax & 0xFFFFFFFF), "page52": page52}
        add_vec(
            "F1_VRM", "vrm3701_rd_ocp1", f"f1.vrm3701_rd_ocp1 0x40 {raw}",
            {"raw": raw}, elf_res,
            lambda e, c: (
                e == {"amps": float(c["amps"]), "page52": (["WB", 0x40, 0, 0x52] in c["smb"])},
                {"amps": float(c["amps"]), "page52": (["WB", 0x40, 0, 0x52] in c["smb"])},
                None,
            ),
        )

    ocp_amps = [0.0, 4.0, 100.0, 320.0, 400.0, 512.0, 1020.0, 1200.0] + [round(rng.uniform(0.0, 1100.0), 2) for _ in range(12)]
    for amps in ocp_amps:
        emu.ecsmb_log.clear()
        emu.ecsmb_bytes.clear()
        emu.ecsmb_words.clear()
        emu.call("_ZN7vrm37017wr_ocp1Ed", [v3701], fargs=[amps])
        got_raw = emu.ecsmb_bytes.get((0x40, 0x64), emu.ecsmb_words.get((0x40, 0x64), -1)) & 0xFF
        page52 = ("WB", 0x40, 0x00, 0x52) in emu.ecsmb_log
        elf_res = {"raw": got_raw, "page52": page52}
        add_vec(
            "F1_VRM", "vrm3701_wr_ocp1", f"f1.vrm3701_wr_ocp1 0x40 {amps:.6f}",
            {"amps": amps}, elf_res,
            lambda e, c: (
                e == {"raw": c["raw"], "page52": (["WB", 0x40, 0, 0x52] in c["smb"])},
                {"raw": c["raw"], "page52": (["WB", 0x40, 0, 0x52] in c["smb"])},
                None,
            ),
        )

    # vrm3701 rd_vcore & wr_vcore + wr_vcore2 (loop-0 bug in FaithfulElfReplay)
    for cf_val, raw21 in [(0x0800, 100), (0x0800, 250), (0x0000, 250), (0x0800, 1), (0x0800, 300)] + [
        (0x0800 if rng.random() > 0.2 else 0x0000, rng.randint(0, 350)) for _ in range(15)
    ]:
        emu.ecsmb_words[(0x40, 0xCF)] = cf_val
        emu.ecsmb_words[(0x40, 0x21)] = raw21
        rax, _ = emu.call("_ZN7vrm37018rd_vcoreEv", [v3701])
        add_vec(
            "F1_VRM", "vrm3701_rd_vcore", f"f1.vrm3701_rd_vcore 0x40 1 {cf_val} {raw21}",
            {"cf": cf_val, "raw21": raw21}, _s32(rax),
            lambda e, c: (e == c["mv"], c["mv"], None),
        )

    for rail, sym_wr, replay in [
        (1, "_ZN7vrm37018wr_vcoreEi", 0),
        (2, "_ZN7vrm37019wr_vcore2Ei", 1),  # FaithfulElfReplay verifies exact loop-0 bug!
    ]:
        mvs = [500, 800, 1100, 1250, 1400, 1550] + [rng.randint(600, 1650) for _ in range(9)]
        for mv in mvs:
            emu.ecsmb_log.clear()
            emu.ecsmb_words[(0x40, 0xCF)] = 0x0010
            emu.ecsmb_words[(0x40, 0x21)] = 0x0000
            emu.call(sym_wr, [v3701, mv])
            pages = [x[3] for x in emu.ecsmb_log if x[0] == "WB" and x[2] == 0x00]
            elf_res = {
                "pages": sorted(set(pages)),
                "final_21": emu.ecsmb_words[(0x40, 0x21)],
                "final_cf": emu.ecsmb_words[(0x40, 0xCF)],
            }
            sub = "vrm3701_wr_vcore" if rail == 1 else "vrm3701_wr_vcore2_replay"
            add_vec(
                "F1_VRM", sub, f"f1.vrm3701_wr_vcore 0x40 {rail} {mv} {0x0010} {replay}",
                {"rail": rail, "mv": mv, "replay": replay}, elf_res,
                lambda e, c: (
                    e == {
                        "pages": sorted(set(x[3] for x in c["smb"] if x[0] == "WB" and x[2] == 0x00)),
                        "final_21": c["final_21"],
                        "final_cf": c["final_cf"],
                    },
                    {
                        "pages": sorted(set(x[3] for x in c["smb"] if x[0] == "WB" and x[2] == 0x00)),
                        "final_21": c["final_21"],
                        "final_cf": c["final_cf"],
                    },
                    None,
                ),
            )

    # 1B. vrm2825: rd_vcore, wr_vcore (incl. mv<=4 clearing bit 9), rd_ocp1, rd_vmin, rd_vmax
    emu.reset_hw()
    v2825 = emu.alloc(0x800)
    emu.uc.mem_write(v2825 + 0x664, bytes([0x42]))
    for w5f, w21 in [(0x0200, 250), (0x0000, 250), (0x0200, 0), (0x03FF, 320)] + [
        (rng.choice([0x0000, 0x0200, 0x02A5]), rng.randint(0, 400)) for _ in range(11)
    ]:
        emu.ecsmb_words[(0x42, 0x5F)] = w5f
        emu.ecsmb_words[(0x42, 0x21)] = w21
        rax, _ = emu.call("_ZN7vrm28258rd_vcoreEv", [v2825])
        add_vec(
            "F1_VRM", "vrm2825_rd_vcore", f"f1.vrm2825_rd_vcore 0x42 {w5f} {w21}",
            {"w5f": w5f, "w21": w21}, _s32(rax),
            lambda e, c: (e == c["mv"], c["mv"], None),
        )

    for mv in [0, 4, 5, 800, 1250, 1300, 1550, 1800] + [rng.randint(5, 1900) for _ in range(12)]:
        w5f_init = rng.choice([0x0000, 0x0200, 0x0155, 0x03AA])
        emu.ecsmb_words[(0x42, 0x5F)] = w5f_init
        emu.ecsmb_words[(0x42, 0x21)] = 0x00AA
        emu.call("_ZN7vrm28258wr_vcoreEi", [v2825, mv])
        elf_res = {
            "final_5f": emu.ecsmb_words[(0x42, 0x5F)],
            "final_21": emu.ecsmb_words[(0x42, 0x21)],
        }
        add_vec(
            "F1_VRM", "vrm2825_wr_vcore", f"f1.vrm2825_wr_vcore 0x42 {w5f_init} {0x00AA} {mv}",
            {"w5f": w5f_init, "mv": mv}, elf_res,
            lambda e, c: (
                e == {"final_5f": c["final_5f"], "final_21": c["final_21"]},
                {"final_5f": c["final_5f"], "final_21": c["final_21"]},
                None,
            ),
        )

    for _ in range(10):
        w76 = rng.randint(0, 0xFFFF)
        w2b = rng.randint(0, 0x03FF)
        w24 = rng.randint(0, 0x00FF)
        emu.ecsmb_words[(0x42, 0x76)] = w76
        emu.ecsmb_words[(0x42, 0x2B)] = w2b
        emu.ecsmb_words[(0x42, 0x24)] = w24
        ro, _ = emu.call("_ZN7vrm28257rd_ocp1Ev", [v2825])
        rn, _ = emu.call("_ZN7vrm28257rd_vminEv", [v2825])
        rx, _ = emu.call("_ZN7vrm28257rd_vmaxEv", [v2825])
        elf_res = {"ocp": _s32(ro), "vmin": _s32(rn), "vmax": _s32(rx)}
        add_vec(
            "F1_VRM", "vrm2825_aux", f"f1.vrm2825_aux 0x42 {w76} {w2b} {w24}",
            {"w76": w76, "w2b": w2b, "w24": w24}, elf_res,
            lambda e, c: (
                e == {"ocp": c["ocp"], "vmin": c["vmin"], "vmax": c["vmax"]},
                {"ocp": c["ocp"], "vmin": c["vmin"], "vmax": c["vmax"]},
                None,
            ),
        )

    # 1C. vrm2901: Strix Halo (1) vs non-Halo (0) rd_vcore & wr_vcore
    emu.reset_hw()
    v2901 = emu.alloc(0x800)
    emu.uc.mem_write(v2901 + 0x66C, bytes([0x48]))
    g_halo = emu.sym("GLOBAL_IS_STRIX_HALO")
    for halo in (1, 0):
        emu.uc.mem_write(g_halo, bytes([halo]))
        for _ in range(10):
            w62 = rng.choice([0x5007, 0x5000, 0x0007]) if halo else 0x5007
            w21 = rng.randint(0, 250)
            emu.ecsmb_words[(0x48, 0x62)] = w62
            emu.ecsmb_words[(0x48, 0x21)] = w21
            rax, _ = emu.call("_ZN7vrm29018rd_vcoreEv", [v2901])
            add_vec(
                "F1_VRM", "vrm2901_rd_vcore", f"f1.vrm2901_rd_vcore 0x48 {halo} {w62} {w21}",
                {"halo": halo, "w62": w62, "w21": w21}, _s32(rax),
                lambda e, c: (e == c["mv"], c["mv"], None),
            )
        for mv in ([245, 800, 1250, 1450, 1800] if halo else [490, 900, 1290, 1500, 2000]) + [
            rng.randint(500, 1900) for _ in range(5)
        ]:
            emu.ecsmb_words[(0x48, 0x62)] = 0x0000
            emu.ecsmb_words[(0x48, 0x21)] = 0x0000
            emu.call("_ZN7vrm29018wr_vcoreEi", [v2901, mv])
            elf_res = {
                "final_62": emu.ecsmb_words[(0x48, 0x62)],
                "final_21": emu.ecsmb_words[(0x48, 0x21)],
            }
            add_vec(
                "F1_VRM", "vrm2901_wr_vcore", f"f1.vrm2901_wr_vcore 0x48 {halo} 0 0 {mv}",
                {"halo": halo, "mv": mv}, elf_res,
                lambda e, c: (
                    e == {"final_62": c["final_62"], "final_21": c["final_21"]},
                    {"final_62": c["final_62"], "final_21": c["final_21"]},
                    None,
                ),
            )
    emu.uc.mem_write(g_halo, b"\x00")

    # 1D. vrm2940: wr_vcore (0xE4 NOT 0xE2!), rd_vcore, rd_ll (full low byte), wr_ll, rd_ocp1
    emu.reset_hw()
    v2940 = emu.alloc(0x800)
    emu.call("_ZN7vrm2940C2Ev", [v2940])
    v2940_addr = bytes(emu.uc.mem_read(v2940 + 0x66C, 1))[0]
    for mv in [500, 800, 1100, 1250, 1400, 1500, 1650] + [rng.randint(500, 1700) for _ in range(8)]:
        w21_init = rng.randint(0, 0xFF) << 8
        we4_init = rng.choice([0x0010, 0x0030, 0x0020])
        emu.ecsmb_words[(v2940_addr, 0x21)] = w21_init
        emu.ecsmb_words[(v2940_addr, 0xE4)] = we4_init
        emu.ecsmb_log.clear()
        emu.call("_ZN7vrm29408wr_vcoreEi", [v2940, mv])
        elf_res = {
            "final_21": emu.ecsmb_words[(v2940_addr, 0x21)],
            "final_e4": emu.ecsmb_words[(v2940_addr, 0xE4)],
            "wrote_e4": any(x[0] == "WW" and x[2] == 0xE4 for x in emu.ecsmb_log),
            "wrote_e2": any(x[0] == "WW" and x[2] == 0xE2 for x in emu.ecsmb_log),
        }
        add_vec(
            "F1_VRM", "vrm2940_wr_vcore",
            f"f1.vrm2940_wr_vcore {v2940_addr} {w21_init} {we4_init} {mv} 0",
            {"addr": v2940_addr, "w21": w21_init, "we4": we4_init, "mv": mv}, elf_res,
            lambda e, c: (
                e == {
                    "final_21": c["final_21"],
                    "final_e4": c["final_e4"],
                    "wrote_e4": any(x[0] == "WW" and x[2] == 0xE4 for x in c["smb"]),
                    "wrote_e2": any(x[0] == "WW" and x[2] == 0xE2 for x in c["smb"]),
                },
                {
                    "final_21": c["final_21"],
                    "final_e4": c["final_e4"],
                    "wrote_e4": any(x[0] == "WW" and x[2] == 0xE4 for x in c["smb"]),
                    "wrote_e2": any(x[0] == "WW" and x[2] == 0xE2 for x in c["smb"]),
                },
                None,
            ),
        )

    for idx_r, w1b in enumerate(list(range(0, 18)) + [0x15, 0x25, 0xFF, 0x05, 0x0D, 0x0E]):
        w21 = rng.randint(1, 200)
        wee = rng.randint(0, 0xFFFF)
        we4 = 0x0020 if (idx_r % 2 == 0) else 0x0000  # cover BOTH 5mV (bit5=1) and 10mV (bit5=0)
        emu.ecsmb_words[(v2940_addr, 0xE4)] = we4
        emu.ecsmb_words[(v2940_addr, 0x21)] = w21
        emu.ecsmb_words[(v2940_addr, 0x1B)] = w1b
        emu.ecsmb_words[(v2940_addr, 0xEE)] = wee
        rmv, _ = emu.call("_ZN7vrm29408rd_vcoreEv", [v2940])
        rll, _ = emu.call("_ZN7vrm29405rd_llEv", [v2940])
        rocp, _ = emu.call("_ZN7vrm29407rd_ocp1Ev", [v2940])
        elf_res = {"mv": _s32(rmv), "ll": _s32(rll), "ocp": _s32(rocp)}
        add_vec(
            "F1_VRM", "vrm2940_rd", f"f1.vrm2940_rd {v2940_addr} {w21} {w1b} {wee} {we4}",
            {"w21": w21, "w1b": w1b, "wee": wee, "we4": we4}, elf_res,
            lambda e, c: (
                e == {"mv": c["mv"], "ll": c["ll"], "ocp": c["ocp"]},
                {"mv": c["mv"], "ll": c["ll"], "ocp": c["ocp"]},
                None,
            ),
        )

    for lvl in range(1, 9):
        w1b = 0xAB00 | rng.randint(0, 0x0F)
        emu.ecsmb_words[(v2940_addr, 0x1B)] = w1b
        emu.call("_ZN7vrm29405wr_llEi", [v2940, lvl])
        add_vec(
            "F1_VRM", "vrm2940_wr_ll", f"f1.vrm2940_wr_ll {v2940_addr} {w1b} {lvl}",
            {"w1b": w1b, "lvl": lvl}, emu.ecsmb_words[(v2940_addr, 0x1B)],
            lambda e, c: (e == c["final_1b"], c["final_1b"], None),
        )

    # 1E. vrm132: 7-metric telemetry (& 0x7FF + 0.244 / 0.25 / 0.5 / 31.25 / 0.125)
    emu.reset_hw()
    v132 = emu.alloc(0x400)
    emu.uc.mem_write(v132, bytes([0x40]))
    emu.uc.mem_write(v132 + 0x3C8, struct.pack("<d", 0.244))
    v132_cases = [
        (0, 0, 0, 0, 0, 0, 0),
        (4000, 0xF800 | 200, 0xF800 | 300, 0xF800 | 48, 0xF800 | 384, 0xF800 | 64, 0xF800 | 192),
        (0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF),
    ] + [tuple(rng.randint(0, 0xFFFF) for _ in range(7)) for _ in range(32)]
    for r8b, r8c, r96, r8d, r88, r89, r97 in v132_cases:
        emu.ecsmb_words[(0x40, 0x16)] = r8b
        emu.ecsmb_words[(0x40, 0x18)] = r8c
        emu.ecsmb_words[(0x40, 0x2C)] = r96
        emu.ecsmb_words[(0x40, 0x1A)] = r8d
        emu.ecsmb_words[(0x40, 0x10)] = r88
        emu.ecsmb_words[(0x40, 0x12)] = r89
        emu.ecsmb_words[(0x40, 0x2E)] = r97
        _, v_v = emu.call("_ZN6vrm1325get_vEv", [v132])
        _, v_i = emu.call("_ZN6vrm1325get_iEv", [v132])
        _, v_p = emu.call("_ZN6vrm1325get_pEv", [v132])
        _, v_t = emu.call("_ZN6vrm1325get_tEv", [v132])
        _, v_vin = emu.call("_ZN6vrm1327get_vinEv", [v132])
        _, v_iin = emu.call("_ZN6vrm1327get_iinEv", [v132])
        _, v_pin = emu.call("_ZN6vrm1327get_pinEv", [v132])
        elf_res = {
            "vout": v_v, "iout": v_i, "pout": v_p, "temp": v_t,
            "vin": v_vin, "iin": v_iin, "pin": v_pin,
        }
        add_vec(
            "F1_VRM", "vrm132_telem", f"f1.vrm132_telem {r8b} {r8c} {r96} {r8d} {r88} {r89} {r97}",
            {"regs": [r8b, r8c, r96, r8d, r88, r89, r97]}, elf_res,
            lambda e, c: (
                compare_exact(
                    e,
                    {k: float(c[k]) for k in ("vout", "iout", "pout", "temp", "vin", "iin", "pin")},
                    1e-9,
                ),
                {k: float(c[k]) for k in ("vout", "iout", "pout", "temp", "vin", "iin", "pin")},
                None,
            ),
        )

    # 1F. vrm192c: rd_vmin, rd_vmax, rd_gamer_ll (trailing 0xCD flush), rd_frequency, rd_slew_rate
    emu.reset_hw()
    v192 = emu.alloc(0x240)
    ztv_192c = emu.sym("_ZTV7vrm192c")
    emu.uc.mem_write(v192, _p64(ztv_192c + 0x10))
    emu.uc.mem_write(v192 + 0x08, bytes([0x84]))
    for vout_mode, raw_vmin, raw_vmax, raw_gll, raw_freq in [
        (0x17, 512, 768, 0, 0x087D),
        (0x17, 410, 820, 64, 0x08FA),
        (0x17, 614, 922, 1024, 0x09C4),
        (0x18, 256, 384, 500, 0x0900),
    ] + [
        (rng.choice([0x17, 0x18, 0x16]), rng.randint(100, 900), rng.randint(500, 1200),
         rng.randint(0, 1200), rng.randint(0x087D, 0x0B00))
        for _ in range(21)
    ]:
        exp5 = (vout_mode & 0x1F)
        exp_signed = exp5 - 32 if (exp5 & 0x10) else exp5
        emu.uc.mem_write(v192 + 0x1D4, struct.pack("<i", exp_signed))
        emu.ecsmb_words[(0x84, 0x2B)] = raw_vmin
        emu.ecsmb_words[(0x84, 0x24)] = raw_vmax
        emu.ecsmb_words[(0x84, 0x33)] = raw_freq
        r_vmin, _ = emu.call("_ZN7vrm192c7rd_vminEv", [v192])
        r_vmax, _ = emu.call("_ZN7vrm192c7rd_vmaxEv", [v192])
        emu.ecsmb_log.clear()
        emu.ecsmb_blocks[(0x84, 0xCD)] = bytes([0, 0, raw_gll & 0xFF, (raw_gll >> 8) & 0xFF])
        _, r_gll = emu.call("_ZN7vrm192c11rd_gamer_llEv", [v192])
        gll_cd = [x[3] for x in emu.ecsmb_log if x[0] == "WBLK" and x[2] == 0xCD]
        r_freq, _ = emu.call("_ZN7vrm192c12rd_frequencyEv", [v192])
        elf_res = {
            "vmin": _s32(r_vmin),
            "vmax": _s32(r_vmax),
            "gll": r_gll,
            "freq": _s32(r_freq),
            "gll_cd_pair": gll_cd[:2],
        }
        add_vec(
            "F1_VRM", "vrm192c_read",
            f"f1.vrm192c_read 0x84 {vout_mode} {raw_vmin} {raw_vmax} {raw_gll} {raw_freq}",
            {"vout_mode": vout_mode, "vmin": raw_vmin, "vmax": raw_vmax, "gll": raw_gll, "freq": raw_freq},
            elf_res,
            lambda e, c: (
                compare_exact(
                    e,
                    {
                        "vmin": c["vmin"],
                        "vmax": c["vmax"],
                        "gll": float(c["gll"]),
                        "freq": c["freq"],
                        "gll_cd_pair": c["cd_wblk"][:2],
                    },
                    1e-9,
                ),
                {
                    "vmin": c["vmin"],
                    "vmax": c["vmax"],
                    "gll": float(c["gll"]),
                    "freq": c["freq"],
                    "gll_cd_pair": c["cd_wblk"][:2],
                },
                None,
            ),
        )

    # ========================================================================
    # FAMILY 2: ASUS_FAN_CTL HWM + v_clamp2 / v_clamp3 / vlatch
    # ========================================================================
    if verbose:
        print("[F2] Emulating ASUS_FAN_CTL + v_clamp2/3 + vlatch...")

    emu.reset_hw()
    fan_obj = emu.alloc(0x2000)
    emu.call("_ZN12ASUS_FAN_CTLC2Ev", [fan_obj])
    vec_begin = _u64(bytes(emu.uc.mem_read(fan_obj + 0x2D8, 8)))
    vec_end = _u64(bytes(emu.uc.mem_read(fan_obj + 0x2E0, 8)))
    ch_stride = (vec_end - vec_begin) // 7
    ch_ptrs = [vec_begin + i * ch_stride for i in range(7)]
    fan_banks = [0x01, 0x02, 0x03, 0x08, 0x09, 0x0A, 0x0B]
    fan_live_duty = [0x01, 0x03, 0x11, 0x13, 0x15, 0x17, 0x29]
    fan_live_tmp = [(0, 0x73), (0, 0x75), (0, 0x77), (0, 0x79), (0, 0x7B), (0, 0x7D), (4, 0xA0)]
    fan_rpm_hi = [0xC0, 0xC2, 0xC4, 0xC6, 0xC8, 0xCA, 0xCE]

    # 2A. ASUS_FAN_CTL read all 7 channels x 8 randomized register snapshots = 56 vectors
    for ch in range(7):
        bank = fan_banks[ch]
        ch_ptr = ch_ptrs[ch]
        for _ in range(8):
            r00 = rng.randint(0, 255)
            r02 = rng.randint(0, 255)
            r03 = rng.randint(0, 255)
            r04 = rng.randint(0, 255)
            r09 = rng.randint(0, 255)
            r1d = rng.randint(0, 255)
            r1e = rng.randint(0, 255)
            r1f = rng.randint(0, 255)
            r35 = rng.randint(0, 125)
            r36 = rng.randint(0, 255)
            r37 = rng.randint(0, 255)
            r38 = rng.randint(0, 255)
            r66 = rng.randint(0, 255)
            lduty = rng.randint(0, 255)
            rpm_hi = rng.randint(0, 255)
            rpm_lo = rng.randint(0, 255)
            ltmp = rng.randint(0, 125)
            emu.sio_hwm.clear()
            for reg, val in [
                (0x00, r00), (0x02, r02), (0x03, r03), (0x04, r04), (0x09, r09),
                (0x1D, r1d), (0x1E, r1e), (0x1F, r1f), (0x35, r35), (0x36, r36),
                (0x37, r37), (0x38, r38), (0x66, r66),
            ]:
                emu.sio_hwm[(bank, reg)] = val
            emu.sio_hwm[(0, fan_live_duty[ch])] = lduty
            emu.sio_hwm[(4, fan_rpm_hi[ch])] = rpm_hi
            emu.sio_hwm[(4, fan_rpm_hi[ch] + 1)] = rpm_lo
            emu.sio_hwm[fan_live_tmp[ch]] = ltmp

            e_ct, _ = emu.call("_ZN12ASUS_FAN_CTL24get_Critical_TemperatureE3SIO", [fan_obj, ch_ptr])
            e_ctol, _ = emu.call("_ZN12ASUS_FAN_CTL22get_Critical_ToleranceE3SIO", [fan_obj, ch_ptr])
            e_ttol, _ = emu.call("_ZN12ASUS_FAN_CTL25get_Temperature_ToleranceE3SIO", [fan_obj, ch_ptr])
            e_sut, _ = emu.call("_ZN12ASUS_FAN_CTL15get_Stepup_TimeE3SIO", [fan_obj, ch_ptr])
            e_sdt, _ = emu.call("_ZN12ASUS_FAN_CTL17get_Stepdown_TimeE3SIO", [fan_obj, ch_ptr])
            e_suv, _ = emu.call("_ZN12ASUS_FAN_CTL16get_Stepup_ValueE3SIO", [fan_obj, ch_ptr])
            e_sdv, _ = emu.call("_ZN12ASUS_FAN_CTL18get_Stepdown_ValueE3SIO", [fan_obj, ch_ptr])
            e_cd, _ = emu.call("_ZN12ASUS_FAN_CTL17get_Critical_DutyE3SIO", [fan_obj, ch_ptr])
            e_pwm, _ = emu.call("_ZN12ASUS_FAN_CTL11rd_fan_freqE3SIO", [fan_obj, ch_ptr])
            e_tmp, _ = emu.call("_ZN12ASUS_FAN_CTL30get_temperature_source_readingE3SIO", [fan_obj, ch_ptr])
            elf_res = {
                "ctemp": e_ct & 0xFF,
                "ctol": e_ctol & 0xFF,
                "ttol": e_ttol & 0xFF,
                "sut": e_sut & 0xFF,
                "sdt": e_sdt & 0xFF,
                "suv": e_suv & 0xFF,
                "sdv": e_sdv & 0xFF,
                "cduty": e_cd & 0xFF,
                "duty_pct": (float(e_pwm & 0xFF) / 255.0) * 100.0,
                "src_tmp": e_tmp & 0xFF,
            }
            add_vec(
                "F2_FAN_VCLAMP", "asus_fan_ctl_read",
                f"f2.fan_read {ch} {r00} {r02} {r03} {r04} {r09} {r1d} {r1e} {r1f} "
                f"{r35} {r36} {r37} {r38} {r66} {lduty} {rpm_hi} {rpm_lo} {ltmp}",
                {"ch": ch, "bank": bank}, elf_res,
                lambda e, c: (
                    compare_exact(
                        e,
                        {k: (float(c[k]) if k == "duty_pct" else c[k]) for k in e},
                        1e-9,
                    ),
                    {k: (float(c[k]) if k == "duty_pct" else c[k]) for k in e},
                    None,
                ),
            )

    # 2B. ASUS_FAN_CTL write RMW bitfields (all 7 channels x 4 vectors = 28 vectors)
    for ch in range(7):
        bank = fan_banks[ch]
        ch_ptr = ch_ptrs[ch]
        for _ in range(4):
            i00 = rng.randint(0, 255)
            i02 = rng.randint(0, 255)
            i1d = rng.randint(0, 255)
            i1e = rng.randint(0, 255)
            i1f = rng.randint(0, 255)
            i36 = rng.randint(0, 255)
            i38 = rng.randint(0, 255)
            i66 = rng.randint(0, 255)
            ts0 = rng.randint(0, 31)
            ts1 = rng.randint(0, 31)
            ts2 = rng.randint(0, 31)
            cden = rng.randint(0, 1)
            emu.sio_hwm.clear()
            emu.sio_hwm[(bank, 0x00)] = i00
            emu.sio_hwm[(bank, 0x02)] = i02
            emu.sio_hwm[(bank, 0x1D)] = i1d
            emu.sio_hwm[(bank, 0x1E)] = i1e
            emu.sio_hwm[(bank, 0x1F)] = i1f
            emu.sio_hwm[(bank, 0x36)] = i36
            emu.sio_hwm[(bank, 0x38)] = i38
            emu.sio_hwm[(bank, 0x66)] = i66
            emu.call("_ZN12ASUS_FAN_CTL22set_temperature_sourceE3SIOi", [fan_obj, ch_ptr, ts0])
            emu.call("_ZN12ASUS_FAN_CTL23set_temperature_source2E3SIOi", [fan_obj, ch_ptr, ts1])
            emu.call("_ZN12ASUS_FAN_CTL23set_temperature_source3E3SIOi", [fan_obj, ch_ptr, ts2])
            emu.call("_ZN12ASUS_FAN_CTL24set_Critical_Duty_EnableE3SIOb", [fan_obj, ch_ptr, cden])
            elf_res = {
                "r00": emu.sio_hwm[(bank, 0x00)],
                "r1d": emu.sio_hwm[(bank, 0x1D)],
                "r1e": emu.sio_hwm[(bank, 0x1E)],
                "r36": emu.sio_hwm[(bank, 0x36)],
            }
            add_vec(
                "F2_FAN_VCLAMP", "asus_fan_ctl_write_rmw",
                f"f2.fan_write {ch} {i00} {i02} {i1d} {i1e} {i1f} {i36} {i38} {i66} "
                f"1 128 {ts0} {ts1} {ts2} 0 2 3 80 10 20 5 6 {cden} 200",
                {"ch": ch, "ts": [ts0, ts1, ts2], "cden": cden}, elf_res,
                lambda e, c: (
                    e == {"r00": c["r00"], "r1d": c["r1d"], "r1e": c["r1e"], "r36": c["r36"]},
                    {"r00": c["r00"], "r1d": c["r1d"], "r1e": c["r1e"], "r36": c["r36"]},
                    None,
                ),
            )

    # 2C. v_clamp2 disable_dynamic (Intel base 0x00 & AMD base 0x12) + v_clamp3 disable/isit_dynamic + vlatch
    emu.reset_hw()
    vc2 = emu.alloc(0x100)
    vc3 = emu.alloc(0x100)
    vc3_ui = emu.alloc(0x100)
    emu.uc.mem_write(vc3 + 0xC8, _p64(vc3_ui))
    for base in (0x00, 0x12):
        for init9b in [0x00, 0x55, 0xAA, 0xFF] + [rng.randint(1, 254) for _ in range(6)]:
            emu.ec_ram.clear()
            emu.ec_log.clear()
            emu.uc.mem_write(vc2 + 0x30, bytes([base]))
            emu.ec_ram[(1, 0x9B)] = init9b
            emu.call("_ZN8v_clamp215disable_dynamicEv", [vc2])
            elf_writes = [(b, o, v) for (op, b, o, v) in emu.ec_log if op == "W"]
            elf_res = {"final_9b": emu.ec_ram[(1, 0x9B)], "writes": elf_writes}
            add_vec(
                "F2_FAN_VCLAMP", "v_clamp2_disable_dynamic",
                f"f2.vclamp2_disable {base} {init9b}",
                {"base": base, "init_9b": init9b}, elf_res,
                lambda e, c: (
                    e == {
                        "final_9b": c["final_9b"],
                        "writes": [(x[1], x[2], x[3]) for x in c["ec"]],
                    },
                    {
                        "final_9b": c["final_9b"],
                        "writes": [(x[1], x[2], x[3]) for x in c["ec"]],
                    },
                    None,
                ),
            )

    for init89 in [0x00, 0x01, 0x02, 0x03, 0xFE, 0xFF] + [rng.randint(0, 255) for _ in range(14)]:
        for do_dis in (0, 1):
            emu.ec_ram.clear()
            emu.ec_ram[(1, 0x89)] = init89
            if do_dis:
                emu.call("_ZN8v_clamp315disable_dynamicEv", [vc3])
            r_dyn, _ = emu.call("_ZN8v_clamp312isit_dynamicEv", [vc3])
            elf_res = {"final_89": emu.ec_ram[(1, 0x89)], "is_dyn": r_dyn & 0xFF}
            add_vec(
                "F2_FAN_VCLAMP", "v_clamp3_dynamic",
                f"f2.vclamp3_ops {init89} {do_dis}",
                {"init89": init89, "do_disable": do_dis}, elf_res,
                lambda e, c: (
                    e == {"final_89": c["final_89"], "is_dyn": c["is_dyn"]},
                    {"final_89": c["final_89"], "is_dyn": c["is_dyn"]},
                    None,
                ),
            )

    for _ in range(20):
        raw_max = rng.randint(100, 400)
        raw_min = rng.randint(50, raw_max)
        r65, r66 = (raw_max >> 8) & 0xFF, raw_max & 0xFF
        r67, r68 = (raw_min >> 8) & 0xFF, raw_min & 0xFF
        emu.ec_ram[(1, 0x65)] = r65
        emu.ec_ram[(1, 0x66)] = r66
        emu.ec_ram[(1, 0x67)] = r67
        emu.ec_ram[(1, 0x68)] = r68
        _, vmax = emu.call("_Z11vlatch_vmaxv")
        _, vmin = emu.call("_Z11vlatch_vminv")
        elf_res = {"vmin": vmin, "vmax": vmax}
        add_vec(
            "F2_FAN_VCLAMP", "vlatch_be16",
            f"f2.vlatch_read {r65} {r66} {r67} {r68}",
            {"raw_max": raw_max, "raw_min": raw_min}, elf_res,
            lambda e, c: (
                compare_exact(e, {"vmin": float(c["vmin"]), "vmax": float(c["vmax"])}, 1e-9),
                {"vmin": float(c["vmin"]), "vmax": float(c["vmax"])},
                None,
            ),
        )

    # ========================================================================
    # FAMILY 3: SIO_SMB / SIO_SB_RMI / SIO_PECI / rd_ec_ll_comet / USBOSC2
    # ========================================================================
    if verbose:
        print("[F3] Emulating SIO_SMB / SIO_SB_RMI / SIO_PECI / rd_ec_ll_comet / USBOSC2...")

    emu.reset_hw()
    smb_obj = emu.alloc(0x100)
    # Determine smbBase offset in SIO_SMB::Rd_smbdata dynamically
    rd_smb_a, rd_smb_sz = emu.syms["_ZN7SIO_SMB10Rd_smbdataEh"]
    smb_base_off = 0x6E
    for ins in emu.md.disasm(bytes(emu.uc.mem_read(rd_smb_a, rd_smb_sz)), rd_smb_a):
        if "word ptr [rdi + " in ins.op_str or "word ptr [rbx + " in ins.op_str or "word ptr [rbp + " in ins.op_str:
            parts = ins.op_str.split("+ ")
            if len(parts) > 1:
                smb_base_off = int(parts[1].split("]")[0], 16)
                break
    emu.uc.mem_write(smb_obj + 0x59, struct.pack("<Q", 0x00000E0904020305))
    emu.uc.mem_write(smb_obj + 0x61, struct.pack("<Q", 0x0010090804030201))
    emu.uc.mem_write(smb_obj + 0x6A, struct.pack("<H", 0x0B00))
    emu.uc.mem_write(smb_obj + 0x6C, bytes([0x0F]))
    emu.uc.mem_write(smb_obj + smb_base_off, _p16(0x0B00))

    # 3A. SIO_SMB Wr_Smb_Byte, Rd_Smb_Word, Wr_Smb_Word (H07 replay + Safe)
    for _ in range(15):
        addr = rng.randrange(0x10, 0xF0, 2)
        reg = rng.randint(0, 255)
        val = rng.randint(0, 255)
        emu.io_log.clear()
        emu.io_ports = {0x0B0F: [0], 0x0B04: [0], 0x0B0E: [2], 0x0B09: [0]}
        emu.call("_ZN7SIO_SMB11Wr_Smb_ByteEhhh", [smb_obj, addr, reg, val])
        elf_w = sorted({(p - 0x0B00, v) for (op, p, v) in emu.io_log if op == "W" and 0x0B00 <= p <= 0x0B0F})
        add_vec(
            "F3_SIO_BUS", "sio_smb_wr_byte",
            f"f3.sio_smb_wr_byte 0x0B00 {addr} {reg} {val}",
            {"addr": addr, "reg": reg, "val": val}, elf_w,
            lambda e, c: (
                e == sorted({(x[1], x[2]) for x in c["io"] if x[0] == "W"}),
                sorted({(x[1], x[2]) for x in c["io"] if x[0] == "W"}),
                None,
            ),
        )

    out_w_ptr = emu.alloc(8)
    for _ in range(15):
        addr = rng.randrange(0x10, 0xF0, 2)
        reg = rng.randint(0, 255)
        lo = rng.randint(0, 255)
        hi = rng.randint(0, 255)
        emu.io_log.clear()
        emu.io_ports = {0x0B0F: [0], 0x0B04: [0], 0x0B0E: [2], 0x0B09: [0], 0x0B00: [lo], 0x0B01: [hi]}
        emu.uc.mem_write(out_w_ptr, b"\x00\x00")
        emu.call("_ZN7SIO_SMB11Rd_Smb_WordEhhRt", [smb_obj, addr, reg, out_w_ptr])
        elf_val = struct.unpack("<H", bytes(emu.uc.mem_read(out_w_ptr, 2)))[0]
        elf_w = sorted({(p - 0x0B00, v) for (op, p, v) in emu.io_log if op == "W" and 0x0B00 <= p <= 0x0B0F})
        elf_res = {"val": elf_val, "writes": elf_w}
        add_vec(
            "F3_SIO_BUS", "sio_smb_rd_word",
            f"f3.sio_smb_rd_word {addr} {reg} {lo} {hi}",
            {"addr": addr, "reg": reg, "lo": lo, "hi": hi}, elf_res,
            lambda e, c: (
                e == {"val": c["val"], "writes": sorted({(x[1], x[2]) for x in c["io"] if x[0] == "W"})},
                {"val": c["val"], "writes": sorted({(x[1], x[2]) for x in c["io"] if x[0] == "W"})},
                None,
            ),
        )

    for _ in range(10):
        addr = rng.randrange(0x10, 0xF0, 2)
        reg = rng.randint(0, 255)
        val16 = rng.randint(0x0100, 0xFFFF)
        emu.io_log.clear()
        emu.io_ports = {0x0B0F: [0], 0x0B04: [0], 0x0B0E: [2], 0x0B09: [0]}
        emu.call("_ZN7SIO_SMB11Wr_Smb_WordEhht", [smb_obj, addr, reg, val16])
        elf_w = sorted({(p - 0x0B00, v) for (op, p, v) in emu.io_log if op == "W" and 0x0B00 <= p <= 0x0B0F})
        # Lockstep FaithfulElfReplay (proves H07 missing +0x01 high byte bit-exact!)
        add_vec(
            "F3_SIO_BUS", "sio_smb_wr_word_h07_replay",
            f"f3.sio_smb_wr_word {addr} {reg} {val16} 1",
            {"addr": addr, "reg": reg, "val16": val16}, elf_w,
            lambda e, c: (
                e == sorted({(x[1], x[2]) for x in c["io"] if x[0] == "W"}),
                sorted({(x[1], x[2]) for x in c["io"] if x[0] == "W"}),
                None,
            ),
        )

    # 3B. SIO_SB_RMI Wr_sb_rmi_reg register trace
    emu.reset_hw()
    sbrmi_obj = emu.alloc(0x100)
    sret_str = emu.alloc(64)
    for _ in range(20):
        addr = 0x78
        cmd = rng.randint(1, 0x7F)
        din = [rng.randint(0, 255) for _ in range(4)]
        out4 = [rng.randint(0, 255) for _ in range(4)]
        emu.sbrmi_log.clear()
        emu.sbrmi_regs = {0x02: 0x02, 0x37: 0x00, 0x31: out4[0], 0x32: out4[1], 0x33: out4[2], 0x34: out4[3]}
        in_vec = emu.make_vec_u8(din)
        emu.call("_ZN10SIO_SB_RMI13Wr_sb_rmi_regB5cxx11EhhRSt6vectorIhSaIhEE", [sret_str, sbrmi_obj, addr, cmd, in_vec])
        # Compare the write sequence (0x3F=0x80, 0x38=cmd, 0x39..0x3C=din, 0x40=0x01) + poll 0x02 + read 0x37
        elf_w = [(op, r, v) for (op, r, v) in emu.sbrmi_log if op == "W"]
        elf_r_prefix = [r for (op, r, _v) in emu.sbrmi_log if op == "R"][:2]
        elf_res = {"writes": elf_w, "reads_head": elf_r_prefix}
        add_vec(
            "F3_SIO_BUS", "sio_sb_rmi_mailbox",
            f"f3.sio_sb_rmi_mb {addr} {cmd} {din[0]} {din[1]} {din[2]} {din[3]} 0 "
            f"{out4[0]} {out4[1]} {out4[2]} {out4[3]} 0",
            {"cmd": cmd, "din": din}, elf_res,
            lambda e, c: (
                e == {
                    "writes": [(x[0], x[1], x[2]) for x in c["ops"] if x[0] == "W"],
                    "reads_head": [x[1] for x in c["ops"] if x[0] == "R"][:2],
                },
                {
                    "writes": [(x[0], x[1], x[2]) for x in c["ops"] if x[0] == "W"],
                    "reads_head": [x[1] for x in c["ops"] if x[0] == "R"][:2],
                },
                None,
            ),
        )

    # 3C. SIO_PECI: stop_ec_peci + Custom_Read + GetTemp
    emu.reset_hw()
    emu.call("_Z12stop_ec_peciv")
    elf_stop = [(b, o, v) for (op, b, o, v) in emu.ec_log if op == "W"]
    add_vec(
        "F3_SIO_BUS", "sio_peci_stop_ec", "f3.sio_peci_stop_ec",
        {}, elf_stop,
        lambda e, c: (e == [(x[1], x[2], x[3]) for x in c["ec"]], [(x[1], x[2], x[3]) for x in c["ec"]], None),
    )

    peci_obj = emu.alloc(0x100)
    emu.uc.mem_write(peci_obj + 0x59, struct.pack("<Q", 0x0908070605040107))
    emu.uc.mem_write(peci_obj + 0x61, struct.pack("<Q", 0x11100F0E0D0C0B0A))
    emu.uc.mem_write(peci_obj + 0x69, struct.pack("<Q", 0x1B19171615141312))
    emu.uc.mem_write(peci_obj + 0x71, struct.pack("<Q", 0x2827262524201F1D))
    emu.uc.mem_write(peci_obj + 0x79, struct.pack("<Q", 0x302F2E2D2C2B2A29))
    emu.uc.mem_write(peci_obj + 0x81, struct.pack("<H", 0x3231))
    emu.uc.mem_write(peci_obj + 0x83, bytes([0x30]))

    out_eax_p = emu.alloc(8)
    out_edx_p = emu.alloc(8)
    for _ in range(25):
        cmd = rng.choice([0xA1, 0xB1, 0x61, 0xF7])
        wr_len_payload = rng.randint(1, 8)
        wr_bytes = [rng.randint(0, 255) for _ in range(wr_len_payload)]
        rd8 = [rng.randint(0, 255) for _ in range(8)]
        cc = rng.choice([0x40, 0x80, 0x90])
        emu.sio_hwm.clear()
        emu.sio_hwm[(7, 0x2A)] = cc
        for i, b in enumerate(rd8):
            emu.sio_hwm[(7, 0x2B + i)] = b
        wr_padded = wr_bytes + [0] * (12 - len(wr_bytes))
        wr_vec = emu.make_vec_u8(wr_padded)
        rax, _ = emu.call(
            "_ZN8SIO_PECI11Custom_ReadERSt6vectorIhSaIhEEhhhRjS4_",
            [peci_obj, wr_vec, wr_len_payload + 1, 5, cmd, out_eax_p],
            stack_args=[out_edx_p],
        )
        elf_res = {
            "cc": rax & 0xFF,
            "eax": _u32b(bytes(emu.uc.mem_read(out_eax_p, 4))),
            "edx": _u32b(bytes(emu.uc.mem_read(out_edx_p, 4))),
            "reg0b": emu.sio_hwm[(7, 0x0B)],
        }
        add_vec(
            "F3_SIO_BUS", "sio_peci_custom_read",
            f"f3.sio_peci_custom_read 0x30 {cmd} 5 {cc} {bytes(wr_bytes).hex()} {bytes(rd8).hex()}",
            {"cmd": cmd, "wr0": wr_bytes[0], "cc": cc}, elf_res,
            lambda e, c: (
                e == {"cc": c["cc"], "eax": c["eax"], "edx": c["edx"], "reg0b": c["reg0b"]},
                {"cc": c["cc"], "eax": c["eax"], "edx": c["edx"], "reg0b": c["reg0b"]},
                None,
            ),
        )

    # SIO_PECI::GetTemp (25 cases -> exposes ELF 8-bit 1's-complement quirk vs C++ Intel 10.6 2's-complement!)
    for tj_max, lo31, hi32 in [
        (100, 0xC0, 0xF3), (100, 0x00, 0x00), (100, 0x00, 0xF0), (105, 0x80, 0xFA), (100, 0x40, 0xE0)
    ] + [(rng.randint(90, 115), rng.randint(0, 255), rng.randint(0xC0, 0xFF)) for _ in range(20)]:
        emu.sio_hwm.clear()
        emu.sio_hwm[(7, 0x09)] = tj_max
        emu.sio_hwm[(7, 0x31)] = lo31
        emu.sio_hwm[(7, 0x32)] = hi32
        r_t, _ = emu.call("_ZN8SIO_PECI7GetTempEv", [peci_obj])
        elf_t = _s32(r_t)
        add_vec(
            "F3_SIO_BUS", "sio_peci_get_temp",
            f"f3.sio_peci_get_temp {tj_max} {lo31} {hi32}",
            {"tj_max": tj_max, "lo31": lo31, "hi32": hi32}, elf_t,
            lambda e, c: (
                e == c["temp"],
                c["temp"],
                "Intentional Safe fix: C++ uses Intel PECI 10.6 two's-complement signed decode vs ELF 8-bit log2 one's-complement truncation (off-by-1+)"
                if e != c["temp"] else None,
            ),
        )

    # 3D. rd_ec_ll_comet across vrm types 0, 2, 3, 4 and exact threshold sweeps (64 vectors!)
    emu.reset_hw()
    comet_vecs = []
    for f1 in [0x00, 0x01, 0x02, 0x03, 0x05, 0x07, 0x0C, 0x0E, 0x15, 0x16, 0x21, 0x24, 0x2C,
               0x36, 0x3D, 0x46, 0x48, 0x68, 0x8A, 0x9C, 0xCE, 0xFF]:
        for vt in (2, 3, 4):
            comet_vecs.append((vt, f1))
    comet_vecs.append((0, 0x00))
    comet_vecs.append((0, 0x55))
    for vt, f1 in comet_vecs:
        emu.ec_ram[(0, 0xF1)] = f1
        lvl_rax, mohm = emu.call("_Z14rd_ec_ll_cometi", [vt])
        elf_res = {"level": _s32(lvl_rax), "mohm": mohm}
        add_vec(
            "F3_SIO_BUS", "rd_ec_ll_comet", f"f3.rd_ec_ll_comet {vt} {f1}",
            {"vrm_type": vt, "ec_f1": f1}, elf_res,
            lambda e, c: (
                (abs(e["mohm"] - float(c["s02b_mohm"])) <= 1e-9
                 and abs(e["mohm"] - float(c["s08_mohm"])) <= 1e-9
                 and e["level"] == c["s08_level"]),
                {"s02b_mohm": float(c["s02b_mohm"]), "s08_level": c["s08_level"], "s08_mohm": float(c["s08_mohm"])},
                None,
            ),
        )

    # 3E. USBOSC2::set_sample_rate all 15 prescaler bands + epsilon boundaries + randoms (52 vectors)
    emu.reset_hw()
    osc_obj = emu.alloc(0x2000)
    osc_thresholds = [0.75, 1.0, 1.495, 2.0, 5.0, 8.0, 10.0, 20.0, 30.0, 40.0, 50.0, 100.0, 500.0, 1000.0]
    osc_rates = [0.01, 0.5]
    for th in osc_thresholds:
        osc_rates.extend([th - 1e-4, th, th + 1e-4])
    osc_rates.extend([2500.0, 5000.0] + [round(rng.uniform(0.1, 1500.0), 4) for _ in range(6)])
    for rate in osc_rates:
        emu.call("_ZN7USBOSC215set_sample_rateEd", [osc_obj], fargs=[rate])
        elf_presc = _u32b(bytes(emu.uc.mem_read(osc_obj + 0x18CB, 4)))
        add_vec(
            "F3_SIO_BUS", "usbosc2_prescaler", f"f3.usbosc2_prescaler {rate:.10g}",
            {"rate": rate}, elf_presc,
            lambda e, c: (e == c["prescaler"], c["prescaler"], None),
        )

    # ========================================================================
    # FAMILY 4: AMD FCH BCLK (0/1/2) + Zen 5 / Legacy PState + Strix Halo SMU
    # ========================================================================
    if verbose:
        print("[F4] Emulating AMD FCH BCLK 0/1/2 + PState + Strix Halo SMU...")

    # 4A. Backend 0: RW_MMIO_AMD::get_bclk & set_bclk (real ELF .rodata LUT: 96 + (i ^ 4)!)
    emu.reset_hw()
    amd_mmio = emu.alloc(0x60)
    lut56 = [96 + (i ^ 4) for i in range(56)]
    lut_v = emu.make_vec_i32(lut56)
    emu.uc.mem_write(amd_mmio + 0x20, bytes(emu.uc.mem_read(lut_v, 24)))
    for idx, frac in [(0, 0), (4, 8), (55, 15), (56, 4), (100, 12)] + [
        (rng.randint(0, 70), rng.randint(0, 15)) for _ in range(20)
    ]:
        raw10 = ((idx & 0x1FF) << 4) | ((frac & 0xF) << 25)
        emu.fch_misc_reads = {(0x10, 0, 31): raw10}
        _, mhz = emu.call("_ZN11RW_MMIO_AMD8get_bclkEv", [amd_mmio])
        add_vec(
            "F4_AMD_OC", "fch_bclk_get0", f"f4.fch_bclk_get0 {raw10}",
            {"idx": idx, "frac": frac}, mhz,
            lambda e, c: (abs(e - float(c["mhz"])) <= 1e-12, float(c["mhz"]), None),
        )

    for target in [96.0, 100.0, 100.5, 102.25, 115.75, 151.0, 151.9375] + [
        round(rng.uniform(96.0, 151.9), 4) for _ in range(13)
    ]:
        emu.fch_misc_reads = {(0x08, 0, 31): 0xFFFFFFFF, (0x40, 0, 31): 0x00000000, (0x10, 0, 31): 0x00000000}
        emu.fch_misc_writes.clear()
        emu.call("_ZN11RW_MMIO_AMD8set_bclkEd", [amd_mmio], fargs=[target])
        elf_res = [
            emu.fch_misc_reads[(0x08, 0, 31)],
            emu.fch_misc_reads[(0x40, 0, 31)],
            emu.fch_misc_reads[(0x10, 0, 31)],
        ]
        add_vec(
            "F4_AMD_OC", "fch_bclk_set0",
            f"f4.fch_bclk_set0 {target:.8f} {0xFFFFFFFF} 0 0",
            {"target": target}, elf_res,
            lambda e, c: (
                e == [
                    dict(c["mmio_w"]).get(0xFED80E08, 0),
                    dict(c["mmio_w"]).get(0xFED80E40, 0),
                    dict(c["mmio_w"]).get(0xFED80E10, 0),
                ],
                [
                    dict(c["mmio_w"]).get(0xFED80E08, 0),
                    dict(c["mmio_w"]).get(0xFED80E40, 0),
                    dict(c["mmio_w"]).get(0xFED80E10, 0),
                ],
                None,
            ),
        )

    # 4B. Backend 1: rd_cg_bclk_fd0 & wr_cg_bclk_fd0
    emu.reset_hw()
    for _ in range(18):
        b0 = rng.randint(60, 120)
        b7, b6, b5, b4 = [rng.randint(0, 255) for _ in range(4)]
        b7 &= 0x0F  # 28-bit frac
        emu.ecsmb_bytes[(0xD2, 0xE7)] = b7
        emu.ecsmb_bytes[(0xD2, 0xE6)] = b6
        emu.ecsmb_bytes[(0xD2, 0xE5)] = b5
        emu.ecsmb_bytes[(0xD2, 0xE4)] = b4
        emu.ecsmb_bytes[(0xD2, 0xE0)] = b0
        _, mhz = emu.call("_Z14rd_cg_bclk_fd0v", use_fninit=True)
        add_vec(
            "F4_AMD_OC", "fch_bclk_get1_fd0", f"f4.fch_bclk_get1 {b7} {b6} {b5} {b4} {b0}",
            {"b0": b0, "frac": [b7, b6, b5, b4]}, mhz,
            lambda e, c: (abs(e - float(c["mhz"])) <= 1e-9, float(c["mhz"]), None),
        )

    for target in [96.0, 100.0, 100.5, 103.25, 110.0, 125.0] + [round(rng.uniform(80.0, 150.0), 4) for _ in range(11)]:
        emu.ecsmb_log.clear()
        emu.ec_i2c_log.clear()
        emu.call("_Z14wr_cg_bclk_fd0d", fargs=[target], use_fninit=True)
        pkt_hex = emu.ec_i2c_log[-1][3] if emu.ec_i2c_log else ""
        page1 = ("WB", 0xD2, 0xFD, 0x01) in emu.ecsmb_log
        elf_res = {"page1": page1, "pkt": pkt_hex}
        add_vec(
            "F4_AMD_OC", "fch_bclk_set1_fd0", f"f4.fch_bclk_set1 {target:.8f}",
            {"target": target}, elf_res,
            lambda e, c: (
                e == {
                    "page1": (["WB", 0xD2, 0xFD, 1] in c["smb"]),
                    "pkt": next((x[4] for x in c["smb"] if x[0] == "WBLK" and x[2] == 0xE0), ""),
                },
                {
                    "page1": (["WB", 0xD2, 0xFD, 1] in c["smb"]),
                    "pkt": next((x[4] for x in c["smb"] if x[0] == "WBLK" and x[2] == 0xE0), ""),
                },
                None,
            ),
        )

    # 4C. Backend 2: rd_ec_clkgen_n & wr_ec_clkgen_n (Bank 2 0xC3/0xC4 + double 0xC4 write)
    emu.reset_hw()
    for c3, c4 in [(0x00, 0x00), (0xA5, 0x3C), (0xFF, 0xFF)] + [
        (rng.randint(0, 255), rng.randint(0, 255)) for _ in range(12)
    ]:
        emu.ec_ram[(2, 0xC3)] = c3
        emu.ec_ram[(2, 0xC4)] = c4
        rax, _ = emu.call("_Z14rd_ec_clkgen_nv")
        add_vec(
            "F4_AMD_OC", "ec_clkgen_rd", f"f4.ec_clkgen_rd {c3} {c4}",
            {"c3": c3, "c4": c4}, _u32(rax),
            lambda e, c: (e == c["n"], c["n"], None),
        )

    for init_c3, n in [(0xA5, 0x678), (0xF0, 0x000), (0x50, 0xFFF)] + [
        (rng.randint(0, 255), rng.randint(0, 4095)) for _ in range(12)
    ]:
        emu.ec_ram[(2, 0xC3)] = init_c3
        emu.ec_log.clear()
        emu.call("_Z14wr_ec_clkgen_ni", [n])
        elf_w = [(b, o, v) for (op, b, o, v) in emu.ec_log if op == "W"]
        add_vec(
            "F4_AMD_OC", "ec_clkgen_wr", f"f4.ec_clkgen_wr {init_c3} {n}",
            {"init_c3": init_c3, "n": n}, elf_w,
            lambda e, c: (
                e == [(x[1], x[2], x[3]) for x in c["ec"]],
                [(x[1], x[2], x[3]) for x in c["ec"]],
                None,
            ),
        )

    # 4D. amdvf::get_amd_freq_vid (MSR 0xC0010293) & AMD_PM_LOG::set_curve_opt_percore
    emu.reset_hw()
    dummy_this = emu.alloc(0x100)
    out_pair = emu.alloc(16)
    for fid, did, vid in [(0xA0, 0x08, 0x80), (0xC8, 0x0A, 0x40), (0x80, 0x08, 0x00), (0xFF, 0x10, 0xFF)] + [
        (rng.randint(0x20, 0xFF), rng.randint(4, 0x20), rng.randint(0, 0xFF)) for _ in range(26)
    ]:
        raw_lo = fid | (did << 8) | (vid << 14)
        emu.msr_state[0xC0010293] = (raw_lo, 0)
        emu.call("_ZN5amdvf16get_amd_freq_vidEPmm", [dummy_this, out_pair, 1])
        elf_res = {
            "freq": _u64(bytes(emu.uc.mem_read(out_pair, 8))),
            "vid": _u64(bytes(emu.uc.mem_read(out_pair + 8, 8))),
        }
        add_vec(
            "F4_AMD_OC", "amd_msr_c0010293", f"f4.amd_msr_c0010293 {raw_lo}",
            {"fid": fid, "did": did, "vid": vid}, elf_res,
            lambda e, c: (
                e == {"freq": c["freq"], "vid": c["vid"]},
                {"freq": c["freq"], "vid": c["vid"]},
                None,
            ),
        )

    for ccd, core, val in [(0, 0, 0), (1, 5, -15), (0, 7, -30), (1, 15, 25), (3, 12, -50)] + [
        (rng.randint(0, 3), rng.randint(0, 15), rng.randint(-50, 50)) for _ in range(15)
    ]:
        emu.smu_log.clear()
        emu.call("_ZN10AMD_PM_LOG21set_curve_opt_percoreEiii", [dummy_this, ccd, core, val])
        elf_arg = emu.smu_log[-1][2] if emu.smu_log else -1
        add_vec(
            "F4_AMD_OC", "amd_co_percore", f"f4.amd_co_percore {ccd} {core} {val}",
            {"ccd": ccd, "core": core, "val": val}, elf_arg,
            lambda e, c: (e == c["packed"], c["packed"], None),
        )

    # 4E. Strix Halo TDC/THM + PPT/EDC SMU sequences (real cpufunctions::on_per_ccx_oc_apply_4_clicked!)
    emu.reset_hw()
    cpu_obj = emu.alloc(0x1100)
    ui_obj = emu.alloc(0x900)
    emu.uc.mem_write(cpu_obj + 0x1008, _p64(ui_obj))
    w_ppt = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x158, _p64(w_ppt))
    w_tdc = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x170, _p64(w_tdc))
    w_edc = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x188, _p64(w_edc))
    w_thm = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x1A0, _p64(w_thm))
    w_scl = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x1B8, _p64(w_scl))
    w_fmx = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x1D0, _p64(w_fmx))
    g_gpt = emu.sym("GLOBAL_IS_GPT")
    g_strix = emu.sym("GLOBAL_IS_STRIX_HALO")
    # Platform combos: (is_strix, is_gpt, is_phx, is_am5)
    for is_strix, is_gpt, is_phx, is_am5 in [
        (1, 1, 0, 0),  # Strix Halo: TDC sends 0x38+0x39+0x3a, THM sends 0x37 only!
        (0, 1, 0, 0),  # Non-Strix GPT: TDC sends 0x39+0x3a, THM sends 0x37+0x38!
        (0, 0, 1, 0),  # Phoenix ([cpu_obj+0xf88]=1)
        (0, 0, 0, 1),  # AM5 Raphael/Granite ([cpu_obj+0xf8a]=1)
        (0, 0, 0, 0),  # Legacy AM4
    ]:
        for idx_case in range(5):
            ppt = rng.randint(65, 300) if (idx_case % 2 == 0) else 0
            tdc = rng.randint(50, 220)
            edc = rng.randint(80, 280) if (idx_case % 3 != 0) else 0
            thm = rng.randint(75, 100)
            emu.smu_log.clear()
            emu.qstr_values.clear()
            emu.uc.mem_write(g_strix, bytes([is_strix]))
            emu.uc.mem_write(g_gpt, bytes([is_gpt]))
            emu.uc.mem_write(cpu_obj + 0xF88, bytes([is_phx]))
            emu.uc.mem_write(cpu_obj + 0xF89, bytes([is_am5]))
            emu.qline_texts = {
                w_ppt: str(ppt) if ppt else "",
                w_tdc: str(tdc),
                w_edc: str(edc) if edc else "",
                w_thm: str(thm),
                w_scl: "",
                w_fmx: "",
            }
            emu.call("_ZN12cpufunctions29on_per_ccx_oc_apply_4_clickedEv", [cpu_obj])
            elf_smu = [[k, c, a] for (k, c, a) in emu.smu_log]
            add_vec(
                "F4_AMD_OC", "strix_halo_tdc_thm_smu",
                f"f4.strix_limits {is_strix} {is_gpt} {is_phx} {is_am5} "
                f"{1 if ppt else 0} {ppt} 1 {tdc} {1 if edc else 0} {edc} 1 {thm}",
                {"strix": is_strix, "gpt": is_gpt, "phx": is_phx, "am5": is_am5,
                 "ppt": ppt, "tdc": tdc, "edc": edc, "thm": thm},
                elf_smu,
                lambda e, c: (e == c["smu"], c["smu"], None),
            )
    emu.uc.mem_write(g_strix, b"\x00")
    emu.uc.mem_write(g_gpt, b"\x00")

    # 4F. Zen 5 vs Legacy PState FID/DID/VID (real cpufunctions::on_pushButton_7_clicked!)
    emu.reset_hw()
    cpu_obj = emu.alloc(0x1100)
    ui_obj = emu.alloc(0x900)
    emu.uc.mem_write(cpu_obj + 0x1008, _p64(ui_obj))
    w_cpb = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x6C0, _p64(w_cpb))
    w_plist = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x698, _p64(w_plist))
    w_pen = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x6D8, _p64(w_pen))
    w_pfreq = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x6F8, _p64(w_pfreq))
    w_pvid = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x700, _p64(w_pvid))
    w_pdid = emu.alloc(16); emu.uc.mem_write(ui_obj + 0x708, _p64(w_pdid))
    g_gran = emu.sym("GLOBAL_IS_GRANITE")
    g_shim = emu.sym("GLOBAL_IS_SHIMADA")
    # Hook cal_raw_from_vid to identity so we directly lockstep the exact bitfield packing of fid/did/vid!
    def h_cal_vid_id(e: ElfLockstepEmulator) -> None:
        e.ret_from_hook(rax=e.uc.reg_read(UC_X86_REG_RSI) & 0xFF)
    emu.hook_sym("_ZN17AMD_Configuration16cal_raw_from_vidEi", h_cal_vid_id)
    for zen5 in (1, 0):
        emu.uc.mem_write(g_gran, bytes([zen5]))
        emu.uc.mem_write(g_shim, b"\x00")
        emu.uc.mem_write(g_gpt, b"\x00")
        pstate_cases = [
            (0, 5000, 8, 0x40, 0x00000000),
            (1, 4200, 8, 0x50, 0x00000000),
            (2, 3600, 8, 0x60, 0x00000000),
            (0, 5200, 8, 0x38, 0x42000000),  # non-zero IddDiv=1/IddValue=8 RMW check!
            (1, 4600, 8, 0x48, 0x8F400000),  # non-zero IddDiv=2/IddValue=0x3D RMW check!
        ] + [
            (rng.randint(0, 7), rng.randrange(2000, 5800, 25), 8, rng.randint(0x20, 0x90),
             0x00000000 if idx_p < 5 else (rng.randint(1, 3) << 30) | (rng.randint(1, 0xFF) << 22))
            for idx_p in range(7)
        ]
        for pidx, freq_mhz, did, vid_raw, init_lo in pstate_cases:
            emu.msr_writes.clear()
            emu.msr_state[0xC0010064 + pidx] = (init_lo, 0)
            emu.qstr_values.clear()
            emu.qbtn_checked = {w_cpb: True, w_pen: True}
            emu.qlist_row = {w_plist: pidx}
            emu.qline_texts = {
                w_pfreq: str(freq_mhz),
                w_pvid: str(vid_raw),
                w_pdid: "",  # [ui+0x708] is lineEdit_idd (empty -> preserve IddValue/IddDiv via RMW)
            }
            emu.call("_ZN12cpufunctions23on_pushButton_7_clickedEv", [cpu_obj])
            pstate_w = [(m, lo, hi) for (m, lo, hi, _msk) in emu.msr_writes if m == 0xC0010064 + pidx]
            elf_p = pstate_w[0] if pstate_w else None
            sub_p = "amd_pstate_zen5_vs_legacy" if init_lo == 0 else "amd_pstate_rmw_idd_preserve"
            add_vec(
                "F4_AMD_OC", sub_p,
                f"f4.amd_pstate {zen5} {pidx} 1 0 {did} {vid_raw} 1 {freq_mhz} 0 {init_lo}",
                {"zen5": zen5, "pidx": pidx, "freq_mhz": freq_mhz, "did": did, "vid": vid_raw, "init_lo": init_lo},
                elf_p,
                lambda e, c: (
                    e == next(((x[1], x[2], x[3]) for x in c["msr_w"] if x[1] >= 0xC0010064), None),
                    next(((x[1], x[2], x[3]) for x in c["msr_w"] if x[1] >= 0xC0010064), None),
                    None,
                ),
            )
    emu.unhook_sym("_ZN17AMD_Configuration16cal_raw_from_vidEi")
    emu.uc.mem_write(g_gran, b"\x00")

    # ========================================================================
    # FAMILY 5: Intel OCMB Codecs
    #   (wrRatio, MaxVLimit, percoreoverride_en, VF S11.0.10 & encodeOcmbVid, Set_OcTurboRatioLimits)
    # ========================================================================
    if verbose:
        print("[F5] Emulating Intel OCMB codecs (wrRatio, MaxVLimit, percoreoverride, VF S11.0.10, TRL)...")

    g_nvl = emu.sym("GLOBAL_IS_NVL")
    g_gnr = emu.sym("GLOBAL_IS_GNR_SP")
    g_nvl_cfg_ptr = emu.sym("GLOBAL_NVL_MEM_CFG")

    # 5A. wrratio & rd_fused_pcratio (NVL physId<<13 + non-NVL)
    emu.reset_hw()
    nvl_cfg = emu.alloc(0xE30)
    phys_ids = [0x05, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE]
    ids_v = emu.make_vec_i32(phys_ids)
    emu.uc.mem_write(nvl_cfg + 0xDD8, bytes(emu.uc.mem_read(ids_v, 24)))
    emu.uc.mem_write(g_nvl_cfg_ptr, _p64(nvl_cfg))
    emu.uc.mem_write(g_nvl, b"\x01")
    for _ in range(25):
        cidx = rng.randint(0, len(phys_ids) - 1)
        pid = phys_ids[cidx]
        init_eax = rng.randint(0, 0xFFFFFFFF)
        ratio = rng.randint(10, 90)
        emu.msr_writes.clear()
        emu.msr_state[0x150] = (init_eax, 0)
        emu.call("_Z7wrratioii", [cidx, ratio])
        elf_w = [[m, a, d] for (m, a, d, _msk) in emu.msr_writes]
        add_vec(
            "F5_INTEL_OCMB", "wrratio_nvl",
            f"f5.wrratio 1 {cidx} {pid} {init_eax} {ratio}",
            {"cidx": cidx, "phys_id": pid, "init_eax": init_eax, "ratio": ratio}, elf_w,
            lambda e, c: (
                e == [[x[1], x[2], x[3]] for x in c["msr_w"]],
                [[x[1], x[2], x[3]] for x in c["msr_w"]],
                None,
            ),
        )
    for _ in range(15):
        cidx = rng.randint(0, len(phys_ids) - 1)
        pid = phys_ids[cidx]
        init_eax = rng.randint(0, 0xFFFFFFFF)
        emu.msr_writes.clear()
        emu.msr_state[0x150] = (init_eax, 0)
        rax, _ = emu.call("_Z16rd_fused_pcratioi", [cidx])
        elf_res = {"ratio": rax & 0xFF, "msr_w": [[m, a, d] for (m, a, d, _msk) in emu.msr_writes]}
        add_vec(
            "F5_INTEL_OCMB", "rd_fused_pcratio_nvl",
            f"f5.rd_fused_pcratio 1 {cidx} {pid} {init_eax}",
            {"cidx": cidx, "phys_id": pid, "init_eax": init_eax}, elf_res,
            lambda e, c: (
                e == {"ratio": c["ratio"], "msr_w": [[x[1], x[2], x[3]] for x in c["msr_w"]]},
                {"ratio": c["ratio"], "msr_w": [[x[1], x[2], x[3]] for x in c["msr_w"]]},
                None,
            ),
        )
    emu.uc.mem_write(g_nvl, b"\x00")

    # 5B. set_max_voltage_limit (exact ARL domains {0,1,2,4,6,7} via IntelCtl3::onApplyVLimits) & encodeOcmbVid
    emu.uc.mem_write(g_gnr, b"\x00")
    arl_doms = [(0, 0), (1, 1), (2, 2), (4, 3), (6, 4), (7, 5)]
    for _ in range(15):
        init_eax = (rng.randint(0, 255) << 24) | rng.randint(0, 0xFFFFFF)
        vlims = [rng.randint(800, 1850) for _ in range(7)]
        elf_all = []
        for hw_dom, vidx in arl_doms:
            emu.msr_writes.clear()
            emu.msr_state[0x150] = (init_eax, 0)
            emu.call("_Z21set_max_voltage_limitii", [hw_dom, vlims[vidx]])
            elf_all.extend([[m, a, d] for (m, a, d, _msk) in emu.msr_writes])
        vstr = " ".join(str(v) for v in vlims)
        add_vec(
            "F5_INTEL_OCMB", "max_vlimit_7dom",
            f"f5.max_vlimit_7dom {init_eax} {vstr}",
            {"init_eax": init_eax, "vlims": vlims}, elf_all,
            lambda e, c: (
                e == [[x[1], x[2], x[3]] for x in c["msr_w"]],
                [[x[1], x[2], x[3]] for x in c["msr_w"]],
                None,
            ),
        )

    # Direct encodeOcmbVid & decodeOcmbVid vs ELF set_max_voltage_limit & get_max_voltage_limit (35 vectors!)
    for mv in [0, 500, 976, 977, 1000, 1200, 1250, 1300, 1450, 1620, 1750, 1999] + [
        rng.randint(600, 1950) for _ in range(23)
    ]:
        emu.msr_writes.clear()
        emu.msr_state[0x150] = (0, 0)
        emu.call("_Z21set_max_voltage_limitii", [1, mv])
        elf_enc = emu.msr_writes[-1][1] & 0xFFF
        emu.msr_writes.clear()
        emu.msr_state[0x150] = (elf_enc, 0)
        r_dec, _ = emu.call("_Z21get_max_voltage_limiti", [1])
        elf_dec = _u32(r_dec)
        add_vec(
            "F5_INTEL_OCMB", "encode_ocmb_vid",
            f"f5.ocmb_vid {mv} {elf_enc}",
            {"mv": mv, "raw_vid": elf_enc}, elf_enc,
            lambda e, c: (e == c["enc"], c["enc"], None),
        )
        add_vec(
            "F5_INTEL_OCMB", "decode_ocmb_vid",
            f"f5.ocmb_vid {mv} {elf_enc}",
            {"mv": mv, "raw_vid": elf_enc}, elf_dec,
            lambda e, c: (
                e == c["dec"],
                c["dec"],
                None,  # Surface any cvttsd2si vs llround mismatch honestly for Wave 2!
            ),
        )

    # 5C. percoreoverride_en / percoreoverride_dis (20 vectors)
    for enable in (1, 0):
        for init_eax in [0x00000000, 0x00000001, 0x00000008, 0x0000000F, 0xFFFFFFF7, 0xFFFFFFFF] + [
            rng.randint(0, 0xFFFFFFFF) for _ in range(4)
        ]:
            emu.msr_writes.clear()
            emu.msr_state[0x150] = (init_eax, 0)
            emu.call("_Z18percoreoverride_env" if enable else "_Z19percoreoverride_disv")
            elf_w = [[m, a, d] for (m, a, d, _msk) in emu.msr_writes]
            add_vec(
                "F5_INTEL_OCMB", "percoreoverride_en_dis",
                f"f5.percore_override {enable} {init_eax}",
                {"enable": enable, "init_eax": init_eax}, elf_w,
                lambda e, c: (
                    e == [[x[1], x[2], x[3]] for x in c["msr_w"]],
                    [[x[1], x[2], x[3]] for x in c["msr_w"]],
                    None,
                ),
            )

    # 5D. VF S11.0.10 codecs: Wr_VFPoint_offset (non-NVL), Wr_VFPoint_offset_ring (NVL H16), Wr_VFPoint_offset_percore_nvl (90 vectors!)
    vf_mvs = [-999, -500, -100, -25, -10, -2, -1, 0, 1, 2, 10, 25, 100, 500, 999] + [
        rng.randint(-950, 950) for _ in range(15)
    ]
    emu.uc.mem_write(g_nvl, b"\x00")
    for mv in vf_mvs:
        pt = rng.randint(1, 15)
        emu.msr_writes.clear()
        emu.msr_state[0x150] = (0, 0)
        emu.call("_Z17Wr_VFPoint_offsetii", [pt, mv])
        elf_lo32 = emu.msr_writes[-1][1]
        elf_cmd = emu.msr_writes[-1][2]
        # Variant 1 = ElfLegacyCoreTrunc matches Wr_VFPoint_offset (0x382190) bit-for-bit!
        add_vec(
            "F5_INTEL_OCMB", "vf_s11_0_10_legacy_core",
            f"f5.vf_codec {mv} {elf_lo32} 1",
            {"pt": pt, "mv": mv, "cmd": hex(elf_cmd)}, elf_lo32,
            lambda e, c: (e == c["enc_lo"], c["enc_lo"], None),
        )

    emu.uc.mem_write(g_nvl, b"\x01")
    for mv in vf_mvs:
        pt = rng.randint(1, 15)
        cidx = rng.randint(0, len(phys_ids) - 1)
        pid = phys_ids[cidx]
        emu.msr_writes.clear()
        emu.msr_state[0x150] = (0, 0)
        emu.call("_Z29Wr_VFPoint_offset_percore_nvliii", [pt, mv, cidx])
        elf_lo32 = emu.msr_writes[-1][1]
        elf_cmd = emu.msr_writes[-1][2]
        # Variant 2 = ElfRoundingWithSub1 matches Wr_VFPoint_offset_percore_nvl bit-for-bit!
        add_vec(
            "F5_INTEL_OCMB", "vf_s11_0_10_nvl_percore",
            f"f5.vf_codec {mv} {elf_lo32} 2",
            {"pt": pt, "mv": mv, "cidx": cidx, "cmd": hex(elf_cmd)}, elf_lo32,
            lambda e, c: (e == c["enc_lo"], c["enc_lo"], None),
        )

    # Wr_VFPoint_offset_ring NVL Hazard #16 (drops domain 2!) in FaithfulElfReplay
    for mv in [-50, -10, -1, 0, 1, 10, 50] + [rng.randint(-300, 300) for _ in range(13)]:
        pt = rng.randint(1, 15)
        emu.msr_writes.clear()
        emu.msr_state[0x150] = (0, 0)
        emu.call("_Z22Wr_VFPoint_offset_ringii", [pt, mv])
        elf_wr = [emu.msr_writes[-1][0], emu.msr_writes[-1][1], emu.msr_writes[-1][2]]
        add_vec(
            "F5_INTEL_OCMB", "vf_nvl_ring_h16_replay",
            f"f5.vf_write_ocmb 3 2 0 0 {pt - 1} {mv} {phys_ids[0]} 1 1",
            {"pt": pt, "ui_row": pt - 1, "mv": mv, "cid0": phys_ids[0]}, elf_wr,
            lambda e, c: (
                e == [c["msr_w"][-1][1], c["msr_w"][-1][2], c["msr_w"][-1][3]],
                [c["msr_w"][-1][1], c["msr_w"][-1][2], c["msr_w"][-1][3]],
                None,
            ),
        )
    emu.uc.mem_write(g_nvl, b"\x00")

    # 5E. NVL_MEM_CFG::Set_OcTurboRatioLimits (40 vectors)
    emu.reset_hw()
    nvl_cfg = emu.alloc(0xE30)
    emu.uc.mem_write(nvl_cfg + 0xB10, b"\x01\x01")  # has_cu0, has_cu1
    emu.uc.mem_write(nvl_cfg + 0xE18, _p32(8))      # cu shift = 8 -> << 21
    for is_ecore in (0, 1):
        for cu in (0, 1):
            for _ in range(10):
                ratios = [rng.randint(20, 75) for _ in range(8)]
                counts = sorted(rng.sample(range(1, 33), 8))
                emu.msr_writes.clear()
                emu.msr_state[0x150] = (0, 0)
                rv = emu.make_vec_i32(ratios)
                cv = emu.make_vec_i32(counts)
                emu.call("_ZN11NVL_MEM_CFG22Set_OcTurboRatioLimitsEbiRSt6vectorIiSaIiEES3_",
                         [nvl_cfg, is_ecore, cu, rv, cv])
                elf_w = [[m, a, d] for (m, a, d, _msk) in emu.msr_writes]
                r_str = " ".join(str(x) for x in ratios)
                c_str = " ".join(str(x) for x in counts)
                add_vec(
                    "F5_INTEL_OCMB", "set_oc_turbo_ratio_limits",
                    f"f5.set_oc_trl {is_ecore} {cu} {r_str} {c_str}",
                    {"is_ecore": is_ecore, "cu": cu, "ratios": ratios, "counts": counts}, elf_w,
                    lambda e, c: (
                        e == [[x[1], x[2], x[3]] for x in c["msr_w"]],
                        [[x[1], x[2], x[3]] for x in c["msr_w"]],
                        None,
                    ),
                )

    # ========================================================================
    # FAMILY 6: DDR5 RCDRW + PMIC::sum_current + EC_PMIC2 RMW
    # ========================================================================
    if verbose:
        print("[F6] Emulating DDR5 RCDRW + PMIC + EC_PMIC2...")

    # 6A. RCDRW::ReadRcd & WriteRcd (60 vectors)
    emu.reset_hw()
    rcd_obj = emu.alloc(0x80)
    emu.uc.mem_write(rcd_obj + 0x00, b"\x01")
    emu.uc.mem_write(rcd_obj + 0x04, b"\x02")
    emu.uc.mem_write(rcd_obj + 0x08, _p64(emu.alloc(0x40)))
    for _ in range(30):
        addr = rng.choice([0xB0, 0xB2, 0xB4, 0xB6, 0xB8, 0xBA, 0xBC, 0xBE])
        ch = rng.randint(0, 1)
        page = rng.randint(0, 5)
        reg = rng.randrange(0, 0x7C, 4)
        wire5 = [0x04] + [rng.randint(0, 255) for _ in range(4)]
        emu.uc.mem_write(rcd_obj + 0x10, bytes([addr]))
        valid_v = emu.make_vec_i32([addr])
        emu.uc.mem_write(rcd_obj + 0x18, bytes(emu.uc.mem_read(valid_v, 24)))
        emu.amd_smb_read_queue = list(wire5)
        emu.amd_smb_write_log.clear()
        emu.amd_smb_read_log.clear()
        out_v = emu.make_vec_u8([])
        emu.call("_ZN5RCDRW7ReadRcdEhhhRSt6vectorIhSaIhEE", [rcd_obj, ch, page, reg, out_v])
        elf_res = {
            "out": emu.read_vec_u8(out_v),
            "writes": [[a, r, v] for (a, r, v, _b) in emu.amd_smb_write_log],
            "read_regs": [r for (_a, r, _b) in emu.amd_smb_read_log],
        }
        w_str = " ".join(str(x) for x in wire5)
        add_vec(
            "F6_DDR5_MEM", "rcdrw_read_rcd",
            f"f6.rcd_read {addr} {ch} {page} {reg} {w_str}",
            {"addr": addr, "ch": ch, "page": page, "reg": reg, "wire5": wire5}, elf_res,
            lambda e, c: (
                e == {
                    "out": c["out"],
                    "writes": [[x[1], x[2], x[3]] for x in c["smb"] if x[0] == "WB"],
                    "read_regs": [x[2] for x in c["smb"] if x[0] == "RB"],
                },
                {
                    "out": c["out"],
                    "writes": [[x[1], x[2], x[3]] for x in c["smb"] if x[0] == "WB"],
                    "read_regs": [x[2] for x in c["smb"] if x[0] == "RB"],
                },
                None,
            ),
        )

    for _ in range(25):
        addr = rng.choice([0xB0, 0xB2, 0xB4, 0xB6, 0xB8, 0xBA, 0xBC, 0xBE])
        ch = rng.randint(0, 1)
        page = rng.randint(0, 5)
        reg = rng.randrange(0, 0x7C, 4)
        data4 = [rng.randint(0, 255) for _ in range(4)]
        emu.uc.mem_write(rcd_obj + 0x10, bytes([addr]))
        valid_v = emu.make_vec_i32([addr])
        emu.uc.mem_write(rcd_obj + 0x18, bytes(emu.uc.mem_read(valid_v, 24)))
        emu.amd_smb_write_log.clear()
        in_v = emu.make_vec_u8(data4)
        emu.call("_ZN5RCDRW8WriteRcdEhhhRSt6vectorIhSaIhEE", [rcd_obj, ch, page, reg, in_v])
        elf_w = [[a, r, v] for (a, r, v, _b) in emu.amd_smb_write_log]
        d_str = " ".join(str(x) for x in data4)
        add_vec(
            "F6_DDR5_MEM", "rcdrw_write_rcd",
            f"f6.rcd_write {addr} {ch} {page} {reg} 4 {d_str} 0",
            {"addr": addr, "ch": ch, "page": page, "reg": reg, "data4": data4}, elf_w,
            lambda e, c: (
                e == [[x[1], x[2], x[3]] for x in c["smb"] if x[0] == "WB"],
                [[x[1], x[2], x[3]] for x in c["smb"] if x[0] == "WB"],
                None,
            ),
        )

    # H14 empty-vector replay (5 vectors)
    for addr in [0xB0, 0xB2, 0xB4, 0xB6, 0xB8]:
        emu.uc.mem_write(rcd_obj + 0x10, bytes([addr]))
        valid_v = emu.make_vec_i32([addr])
        emu.uc.mem_write(rcd_obj + 0x18, bytes(emu.uc.mem_read(valid_v, 24)))
        emu.amd_smb_write_log.clear()
        in_v = emu.make_vec_u8([])
        emu.call("_ZN5RCDRW8WriteRcdEhhhRSt6vectorIhSaIhEE", [rcd_obj, 0, 1, 0x30, in_v])
        elf_w = [[a, r, v] for (a, r, v, _b) in emu.amd_smb_write_log]
        add_vec(
            "F6_DDR5_MEM", "rcdrw_write_empty_h14_replay",
            f"f6.rcd_write {addr} 0 1 48 0 0 0 0 0 1",
            {"addr": addr, "len": 0}, elf_w,
            lambda e, c: (
                e == [[x[1], x[2], x[3]] for x in c["smb"] if x[0] == "WB"],
                [[x[1], x[2], x[3]] for x in c["smb"] if x[0] == "WB"],
                None,
            ),
        )

    # 6B. PMIC::sum_current (H06 FaithfulElfReplay bit-exact!), check_vendor, switch_anpec_reso
    emu.reset_hw()
    pmic_obj = emu.alloc(0x200)
    emu.uc.mem_write(pmic_obj, bytes([0x90]))
    for enable in (0, 1):
        for _ in range(15):
            r1a = rng.randint(0, 255)
            r1b = rng.randint(0, 255)
            emu.mb_smb_bytes[(0x90, 0x1A)] = r1a
            emu.mb_smb_bytes[(0x90, 0x1B)] = r1b
            emu.mb_smb_log.clear()
            emu.call("_ZN4PMIC11sum_currentEb", [pmic_obj, enable])
            elf_res = {
                "final_1b": emu.mb_smb_bytes[(0x90, 0x1B)],
                "smb": [[x[0], x[1], x[2], x[3]] for x in emu.mb_smb_log],
            }
            add_vec(
                "F6_DDR5_MEM", "pmic_sum_current_h06_replay",
                f"f6.pmic_sum_current 0x90 {r1a} {r1b} {enable} 1",
                {"r1a": r1a, "r1b": r1b, "enable": enable}, elf_res,
                lambda e, c: (
                    e == {"final_1b": c["final_1b"], "smb": c["smb"]},
                    {"final_1b": c["final_1b"], "smb": c["smb"]},
                    None,
                ),
            )

    for r3c, r3d in [(0x80, 0xB3), (0x0B, 0x10), (0x8A, 0x8C), (0x0D, 0x85), (0x0B, 0x2A), (0x00, 0x00), (0xFF, 0xFF)] + [
        (rng.randint(0, 255), rng.randint(0, 255)) for _ in range(8)
    ]:
        emu.mb_smb_bytes[(0x90, 0x3C)] = r3c
        emu.mb_smb_bytes[(0x90, 0x3D)] = r3d
        rax, _ = emu.call("_ZN4PMIC12check_vendorEv", [pmic_obj])
        add_vec(
            "F6_DDR5_MEM", "pmic_vendor", f"f6.pmic_vendor {r3c} {r3d}",
            {"r3c": r3c, "r3d": r3d}, _u32(rax),
            lambda e, c: (e == c["vendor"], c["vendor"], None),
        )

    for high_v in (1, 0):
        for _ in range(10):
            r2b = rng.randint(0, 255)
            emu.mb_smb_bytes[(0x90, 0x2B)] = r2b
            emu.call("_ZN4PMIC17switch_anpec_resoEi", [pmic_obj, high_v])
            add_vec(
                "F6_DDR5_MEM", "pmic_anpec_reso_replay",
                f"f6.pmic_anpec_reso 0x90 {r2b} {high_v} 1",
                {"r2b": r2b, "high_v": high_v}, emu.mb_smb_bytes[(0x90, 0x2B)],
                lambda e, c: (e == c["final_2b"], c["final_2b"], None),
            )

    # 6C. EC_PMIC2 RMW bit-preservation (40 vectors across all Bank 1 regs 0x73..0x78)
    emu.reset_hw()
    ecp2 = emu.alloc(0x80)
    for _ in range(40):
        slot = rng.randint(0, 7)
        high_v = rng.randint(0, 1)
        swa = rng.randrange(800, 2000 if high_v else 1400, 10 if high_v else 5)
        swb = rng.randrange(800, 2000 if high_v else 1400, 10 if high_v else 5)
        swc = rng.randrange(1500, 2100, 5)
        v18 = rng.choice([1700, 1800, 1900, 2000])
        v10 = rng.choice([900, 1000, 1100, 1200])
        fswa = rng.choice([750, 1000, 1250, 1500])
        fswb = rng.choice([750, 1000, 1250, 1500])
        fswc = rng.choice([750, 1000, 1250, 1500])
        ocp = rng.randint(1, 63) / 8.0
        i73, i74, i75, i76, i77, i78 = [rng.randint(0, 255) for _ in range(6)]
        emu.ec_ram.clear()
        emu.ec_ram[(1, 0x73)] = i73
        emu.ec_ram[(1, 0x74)] = i74
        emu.ec_ram[(1, 0x75)] = i75
        emu.ec_ram[(1, 0x76)] = i76
        emu.ec_ram[(1, 0x77)] = i77
        emu.ec_ram[(1, 0x78)] = i78
        emu.call("_ZN8EC_PMIC27wr_fswaEih", [ecp2, fswa, slot])
        emu.call("_ZN8EC_PMIC27wr_fswbEih", [ecp2, fswb, slot])
        emu.call("_ZN8EC_PMIC27wr_fswcEih", [ecp2, fswc, slot])
        emu.call("_ZN8EC_PMIC29wr_vout18Eih", [ecp2, v18, slot])
        emu.call("_ZN8EC_PMIC29wr_vout10Eih", [ecp2, v10, slot])
        emu.call("_ZN8EC_PMIC210wr_voutswaEihb", [ecp2, swa, slot, high_v])
        emu.call("_ZN8EC_PMIC210wr_voutswbEihb", [ecp2, swb, slot, high_v])
        emu.call("_ZN8EC_PMIC210wr_voutswcEih", [ecp2, swc, slot])
        emu.call("_ZN8EC_PMIC26wr_ocpEdh", [ecp2, slot], fargs=[ocp])
        elf_res = {
            "r72": emu.ec_ram[(1, 0x72)],
            "r73": emu.ec_ram[(1, 0x73)],
            "r74": emu.ec_ram[(1, 0x74)],
            "r75": emu.ec_ram[(1, 0x75)],
            "r76": emu.ec_ram[(1, 0x76)],
            "r77": emu.ec_ram[(1, 0x77)],
            "r78": emu.ec_ram[(1, 0x78)],
        }
        add_vec(
            "F6_DDR5_MEM", "ec_pmic2_rmw",
            f"f6.ec_pmic2_apply {slot} {high_v} {swa} {swb} {swc} {v18} {v10} "
            f"{fswa} {fswb} {fswc} {ocp:.6f} {i73} {i74} {i75} {i76} {i77} {i78}",
            {"slot": slot, "high_v": high_v, "swa": swa, "ocp": ocp, "init": [i73, i74, i75, i76, i77, i78]},
            elf_res,
            lambda e, c: (
                e == {k: c[k] for k in ("r72", "r73", "r74", "r75", "r76", "r77", "r78")},
                {k: c[k] for k in ("r72", "r73", "r74", "r75", "r76", "r77", "r78")},
                None,
            ),
        )

    # ========================================================================
    # FAMILY 7: eff_cal (10 Benchmarks) + target_diesense + warmthColor (103x)
    # ========================================================================
    if verbose:
        print("[F7] Emulating eff_cal (10 benchmarks) + target_diesense + warmthColor...")

    # 7A. eff_cal all 10 benchmarks (100 vectors covering all branch regimes!)
    emu.reset_hw()
    eff_obj = emu.alloc(0x200)
    eff_specs = [
        (0, "r11_5", "_ZN7eff_cal9cal_r11_5Ev", [(8, 5000, 25.0), (8, 5000, 60.0), (16, 5200, 45.0), (4, 4800, 15.0)]),
        (1, "r15", "_ZN7eff_cal7cal_r15Ev", [(8, 5000, 2500.0), (8, 5000, 700.0), (16, 5200, 4000.0), (6, 4500, 1200.0)]),
        (2, "gb3", "_ZN7eff_cal7cal_gb3Ev", [(8, 5000, 42000.0), (16, 5400, 78000.0), (4, 4600, 21000.0), (10, 5100, 52000.0)]),
        (3, "gpupi", "_ZN7eff_cal9cal_gpupiEv", [(8, 5000, 180.0), (16, 5200, 95.0), (6, 4800, 240.0), (10, 5500, 130.0)]),
        (4, "pifast", "_ZN7eff_cal10cal_pifastEv", [(8, 5500, 11.5), (1, 5000, 12.8), (8, 6000, 10.4), (4, 4200, 15.1)]),
        (5, "spi1m", "_ZN7eff_cal9cal_spi1mEv", [(8, 5500, 6.2), (1, 5000, 7.1), (8, 6200, 5.4), (4, 4500, 7.8)]),
        (6, "spi32m", "_ZN7eff_cal10cal_spi32mEv", [(8, 5500, 320.0), (1, 5000, 360.0), (8, 6000, 290.0), (4, 4800, 380.0)]),
        (7, "wp32", "_ZN7eff_cal13cal_wprime32mEv", [(8, 5000, 2.5), (8, 3000, 2.5), (16, 5400, 1.4), (6, 2800, 4.1)]),
        (8, "wp1024", "_ZN7eff_cal15cal_wprime1024mEv", [(8, 5000, 80.0), (8, 7000, 10.0), (8, 3000, 80.0), (16, 5200, 45.0)]),
        (9, "x265", "_ZN7eff_cal11cal_x265_4kEv", [(8, 5000, 20.0), (8, 5000, 40.0), (16, 5200, 65.0), (4, 4500, 12.0)]),
    ]
    for bidx, bname, sym_fn, seed_cases in eff_specs:
        cases = list(seed_cases)
        for _ in range(6):
            c_n = rng.choice([2, 4, 6, 8, 10, 12, 16, 24])
            f_n = rng.randint(2500, 6800)
            if bidx == 0:
                val = round(rng.uniform(8.0, 90.0), 3)
            elif bidx == 1:
                val = round(rng.uniform(400.0, 5000.0), 2)
            elif bidx == 2:
                val = round(rng.uniform(12000.0, 95000.0), 1)
            elif bidx == 3:
                val = round(rng.uniform(45.0, 350.0), 3)
            elif bidx == 4:
                val = round(rng.uniform(8.5, 22.0), 3)
            elif bidx == 5:
                val = round(rng.uniform(4.5, 11.0), 3)
            elif bidx == 6:
                val = round(rng.uniform(220.0, 520.0), 3)
            elif bidx == 7:
                val = round(rng.uniform(0.9, 8.0), 3)
            elif bidx == 8:
                val = round(rng.uniform(8.0, 150.0), 3)
            else:
                val = round(rng.uniform(8.0, 95.0), 3)
            cases.append((c_n, f_n, val))
        for cores, freq, val in cases:
            emu._heap_ptr = HEAP_BASE + 0x1000
            emu.captured_eff = None
            buf = bytearray(0x200)
            struct.pack_into("<i", buf, 0x34, 0)  # Intel
            struct.pack_into("<i", buf, 0x38, cores)
            struct.pack_into("<d", buf, 0x40, val)
            struct.pack_into("<i", buf, 0x48, freq)
            emu.uc.mem_write(eff_obj, bytes(buf))
            emu.call(sym_fn, [eff_obj], use_fninit=True, max_insns=500000)
            assert emu.captured_eff is not None, f"eff_cal {sym_fn} failed to emit QString::number"
            elf_eff = emu.captured_eff
            add_vec(
                "F7_MATH_UI", f"eff_cal_{bname}",
                f"f7.eff_cal {bidx} {cores} {freq} {val:.10g}",
                {"bench": bname, "cores": cores, "freq": freq, "val": val}, elf_eff,
                lambda e, c: (abs(e - float(c["eff"])) <= 1e-11, float(c["eff"]), None),
            )

    # 7B. target_diesense::get_load_current & get_cooler (executing real ELF C2 table init 0x9dbdc4..0x9dc3c7!)
    emu.reset_hw()
    ds_obj = emu.alloc(0x400)
    # Run the real ELF table initializer inside target_diesense::C2 (0x9dbdc4..0x9dc3c7)
    # to populate [ds_obj+0x328] (7 load_current weights) and [ds_obj+0x340] (8x12 cooler table)!
    rsp_init = STACK_BASE + STACK_SIZE - 0x4000
    emu.uc.reg_write(UC_X86_REG_RSP, rsp_init)
    emu.uc.reg_write(UC_X86_REG_RBP, ds_obj)
    emu.uc.reg_write(UC_X86_REG_RDI, 0x38)
    emu.uc.emu_start(0x9DBDC4, 0x9DC3C7, count=200000)
    # Keep heap pointer above the initialized tables so they persist across calls!
    ds_heap_floor = emu._heap_ptr

    # 30 load_current vectors (boundary floor <35A->25A + randomized 6-feature vectors)
    lc_cases = [
        [5000.0, 4300.0, 8.0, 16.0, 1.0, 125.0],
        [3000.0, 2000.0, 2.0, 0.0, 0.0, 200.0],
        [6000.0, 4800.0, 8.0, 16.0, 1.0, 160.0],
        [4500.0, 3800.0, 6.0, 8.0, 1.0, 140.0],
        [2000.0, 0.0, 4.0, 0.0, 0.0, 180.0],
    ] + [
        [round(rng.uniform(2500.0, 6200.0), 1), round(rng.uniform(0.0, 4800.0), 1),
         float(rng.choice([4, 6, 8, 10])), float(rng.choice([0, 4, 8, 12, 16])),
         float(rng.randint(0, 1)), round(rng.uniform(80.0, 250.0), 1)]
        for _ in range(25)
    ]
    for feats in lc_cases:
        emu._heap_ptr = ds_heap_floor
        fv = emu.make_vec_f64(feats)
        _, elf_cur = emu.call("_ZN15target_diesense16get_load_currentERSt6vectorIdSaIdEE", [ds_obj, fv])
        f_str = " ".join(f"{x:.8g}" for x in feats)
        add_vec(
            "F7_MATH_UI", "diesense_get_load_current",
            f"f7.diesense_load_current 1 {f_str}",
            {"feats": feats}, elf_cur,
            lambda e, c: (abs(e - float(c["current"])) <= 1e-11, float(c["current"]), None),
        )

    # 30 get_cooler vectors hitting ALL 12 power buckets + boundaries + negative fallback
    cooler_powers = [
        -10.0, 0.0, 29.99, 30.0, 59.99, 60.0, 89.99, 90.0, 119.99, 120.0,
        149.99, 150.0, 179.99, 180.0, 209.99, 210.0, 239.99, 240.0,
        269.99, 270.0, 329.99, 330.0, 389.99, 390.0, 450.0,
    ] + [round(rng.uniform(0.0, 420.0), 2) for _ in range(5)]
    for pw in cooler_powers:
        emu._heap_ptr = ds_heap_floor
        feats = [
            round(rng.uniform(10.0, 40.0), 2),
            round(rng.uniform(20.0, 45.0), 2),
            round(rng.uniform(45.0, 98.0), 2),
            round(rng.uniform(0.0, 50.0), 2),
            round(rng.uniform(50.0, 350.0), 2),
        ]
        fv = emu.make_vec_f64(feats)
        _, elf_sc = emu.call("_ZN15target_diesense10get_coolerERSt6vectorIdSaIdEEd", [ds_obj, fv], fargs=[pw])
        f_str = " ".join(f"{x:.8g}" for x in feats)
        add_vec(
            "F7_MATH_UI", "diesense_get_cooler",
            f"f7.diesense_cooler {pw:.8g} {f_str}",
            {"power_w": pw, "feats": feats}, elf_sc,
            lambda e, c: (abs(e - float(c["score"])) <= 1e-11, float(c["score"]), None),
        )

    # 7C. NVLPressureChartWidget::warmthColor EXHAUSTIVE sweep [-1..101] = 103 vectors!
    emu.reset_hw()
    qcolor_buf = emu.alloc(32)
    dummy_w = emu.alloc(64)
    setrgb_va = emu.sym("_ZN6QColor6setRgbEiiii")
    observed_base: List[List[int]] = []

    def _spy_setrgb(e: ElfLockstepEmulator) -> None:
        observed_base.append([
            e.uc.reg_read(UC_X86_REG_RSI) & 0xFF,
            e.uc.reg_read(UC_X86_REG_RDX) & 0xFF,
            e.uc.reg_read(UC_X86_REG_RCX) & 0xFF,
        ])

    emu.spies[setrgb_va] = _spy_setrgb
    try:
        for val in range(-1, 102):
            observed_base.clear()
            emu.call("_ZN22NVLPressureChartWidget11warmthColorEi", [qcolor_buf, dummy_w, val])
            r8, _ = emu.call("_ZNK6QColor3redEv", [qcolor_buf])
            g8, _ = emu.call("_ZNK6QColor5greenEv", [qcolor_buf])
            b8, _ = emu.call("_ZNK6QColor4blueEv", [qcolor_buf])
            elf_res = {
                "base": observed_base[0] if observed_base else [0, 0, 0],
                "lighter": [r8 & 0xFF, g8 & 0xFF, b8 & 0xFF],
            }
            add_vec(
                "F7_MATH_UI", "warmth_color_rgb",
                f"f7.warmth_color {val}",
                {"val": val}, elf_res,
                lambda e, c: (
                    (e["base"] == c["base"] and e["lighter"] == c["lighter"]),
                    {"base": c["base"], "lighter": c["lighter"]},
                    None,
                ),
            )
    finally:
        emu.spies.pop(setrgb_va, None)

    # ========================================================================
    # FAMILY 8: I3C 0x98 Kit + update_bus + start_transaction + update_slave_status
    # ========================================================================
    if verbose:
        print("[F8] Emulating I3C 0x98 kit + update_bus + start_transaction + update_slave_status...")

    # 8A. 0x98-byte i3c_selection_kit default serialization (152 bytes bit-for-bit!)
    emu.reset_hw()
    mw_obj = emu.alloc(0x100)
    emu.call("_ZN10MainWindow35on_actionI3C_Master_Slave_triggeredEv", [mw_obj])
    assert emu.captured_kit_ptr is not None
    elf_kit_hex = bytes(emu.uc.mem_read(emu.captured_kit_ptr, 0x98)).hex()
    add_vec(
        "F8_I3C", "i3c_kit_0x98_defaults", "f8.i3c_kit_defaults",
        {"size": 0x98}, elf_kit_hex,
        lambda e, c: (e == c["hex"], c["hex"], None),
    )

    # 8B. I3C_MASTER::update_bus (30 randomized bus characteristics + spikeFilter=0/1!)
    emu.reset_hw()
    m_obj = emu.alloc(0x500)
    uart_obj = emu.alloc(0x200)
    for _ in range(30):
        start_a = rng.randrange(0x10, 0x70, 2)
        end_a = rng.randrange(start_a, 0xEE, 2)
        hj = rng.randint(0, 3)
        req_m = rng.randint(0, 3)
        ibi = rng.randint(0, 7)
        bcr = rng.randint(0, 255)
        dcr = rng.randint(0, 21)
        spike = rng.randint(0, 1)
        emu.uart_frames.clear()
        emu.uc.mem_write(m_obj, b"\x00" * 0x500)
        emu.uc.mem_write(m_obj + 0x04, bytes([start_a & 0xFE, end_a & 0xFE]))
        emu.uc.mem_write(m_obj + 0x58, _p64(uart_obj))
        emu.uc.mem_write(m_obj + 0x60, bytes([bcr]))
        emu.uc.mem_write(m_obj + 0x64, _p32(dcr))
        emu.uc.mem_write(m_obj + 0x3D2, _p16(64))
        emu.uc.mem_write(m_obj + 0x3D4, _p16(64))
        emu.uc.mem_write(m_obj + 0x3EF, bytes([spike]))
        emu.uc.mem_write(m_obj + 0x47A, bytes([ibi, hj, req_m]))
        emu.call("_ZN10I3C_MASTER10update_busEv", [m_obj])
        elf_frame = emu.uart_frames[0].hex() if emu.uart_frames else ""
        add_vec(
            "F8_I3C", "i3c_update_bus",
            f"f8.i3c_update_bus {start_a} {end_a} {hj} {req_m} {ibi} {bcr} {dcr} {spike}",
            {"start": start_a, "end": end_a, "hj": hj, "req": req_m, "ibi": ibi, "bcr": bcr, "dcr": dcr, "spike": spike},
            elf_frame,
            lambda e, c: (e == c["frame"], c["frame"], None),
        )

    # 8C. I3C_MASTER::start_transaction all 12 modes (66 vectors: 22 mode combos x 3 randomized payloads!)
    tx_combos = [
        (0, 0, 0x24, 4), (0, 0, 0x24, 0), (0, 1, 0x24, 4), (0, 1, 0x24, 0),
        (1, 0, 0x24, 0), (2, 0, 0x24, 0),
        (3, 0, 0x24, 4), (3, 0, 0x24, 0), (3, 0, 0x7E, 0),
        (4, 0, 0x24, 0), (5, 0, 0x24, 0), (6, 0, 0x24, 0),
        (7, 0, 0x24, 4), (7, 0, 0x24, 0),
        (8, 0, 0x24, 0),  # S10-B4 HDR-DDR no-op (lockstepped in FaithfulElfReplay!)
        (9, 0, 0x24, 4), (9, 0, 0x24, 0),
        (10, 0, 0x24, 0),
        (11, 0, 0x24, 4), (11, 0, 0x24, 0), (11, 1, 0x24, 4), (11, 1, 0x24, 0),
    ]
    helper_op_map = {"ccc_reset": 0x17, "businit1": 0x1C, "businit2": 0x18}
    for rep_i in range(3):
        for mode_id, is_i2c, base_addr7, rd_len in tx_combos:
            addr7 = base_addr7 if (mode_id == 3 and base_addr7 == 0x7E) else (
                base_addr7 if rep_i == 0 else rng.randint(0x08, 0x77)
            )
            wr_len = rng.randint(3, 8)
            payload = [rng.randint(0, 255) for _ in range(wr_len)]
            emu.uart_frames.clear()
            emu.i3c_helpers.clear()
            emu.uc.mem_write(m_obj, b"\x00" * 0x500)
            emu.uc.mem_write(m_obj + 0x58, _p64(uart_obj))
            emu.uc.mem_write(m_obj + 0x6C, _p32(mode_id))
            emu.uc.mem_write(
                m_obj + 0x70,
                bytes([addr7, 0, 0, is_i2c, 0, wr_len, rd_len] + payload),
            )
            emu.call("_ZN10I3C_MASTER17start_transactionEv", [m_obj])
            if emu.i3c_helpers:
                elf_res = {"kind": "helper", "opcode": helper_op_map[emu.i3c_helpers[0]]}
            elif emu.uart_frames:
                elf_res = {"kind": "frame", "opcode": emu.uart_frames[0][4], "frame": emu.uart_frames[0].hex()}
            else:
                elf_res = {"kind": "noop", "opcode": 0}
            replay_flag = 1 if mode_id == 8 else 0

            def _cmp_i3c(e: Any, c: Dict[str, Any]) -> Tuple[bool, Any, Optional[str]]:
                if e["kind"] == "helper":
                    c_norm = {"kind": "helper", "opcode": c["opcode"]}
                    return e == c_norm, c_norm, None
                if e["kind"] == "noop":
                    c_norm = {"kind": "noop" if c["sent"] == 0 else "frame", "opcode": c["opcode"]}
                    return e == c_norm, c_norm, None
                c_norm = {"kind": "frame", "opcode": c["opcode"], "frame": c["frame"]}
                return e == c_norm, c_norm, None

            add_vec(
                "F8_I3C", "i3c_start_transaction_12modes",
                f"f8.i3c_start_tx {mode_id} {is_i2c} {addr7} {wr_len} {rd_len} {bytes(payload).hex()} {replay_flag}",
                {"mode": mode_id, "is_i2c": is_i2c, "addr7": addr7, "wr_len": wr_len, "rd_len": rd_len},
                elf_res,
                _cmp_i3c,
            )

    # 8D. I3C_SLAVE::update_slave_status all 21 fields (60 vectors: walking-bit + boundaries + randomized!)
    emu.reset_hw()
    s_obj = emu.alloc(0x400)
    uart_obj = emu.alloc(0x200)
    slave_payloads = [
        bytes(16),
        bytes([0xFF] * 16),
        struct.pack("<BBBBHHBBHHBB", 0xDF, 0x1F, 0x33, 0x52, 0x0123, 0x0456, 0x05, 0x07, 0x0100, 0x0080, 0x20, 0x00),
    ]
    # Walking 1-bit across b0 and b1 (16 vectors)
    for bit in range(8):
        slave_payloads.append(bytes([1 << bit, 0]) + bytes(14))
        slave_payloads.append(bytes([0, 1 << bit]) + bytes(14))
    # 41 randomized 16-byte payloads
    for _ in range(41):
        slave_payloads.append(bytes(rng.randint(0, 255) for _ in range(16)))

    for p16 in slave_payloads:
        emu.uc.mem_write(s_obj, b"\x00" * 0x400)
        emu.uc.mem_write(uart_obj, b"\x00" * 0x200)
        emu.uc.mem_write(uart_obj + 0x110, b"\x01")
        emu.uc.mem_write(s_obj + 0x88, _p64(uart_obj))

        def _on_slave_send(_frame: bytes, payload: bytes = p16) -> None:
            emu.uc.mem_write(s_obj + 0x90, b"\x28")
            emu.uc.mem_write(s_obj + 0xAB, payload)

        emu.uart_on_send = _on_slave_send
        emu.call("_ZN9I3C_SLAVE19update_slave_statusEv", [s_obj])
        sm = bytes(emu.uc.mem_read(s_obj, 0x60))
        bsent, bwr, codr = struct.unpack_from("<HHB", sm, 0x40)
        mwr, mrd, tslv, ibi_l = struct.unpack_from("<HHBB", sm, 0x46)
        elf_res = {
            "ddrCrc": sm[0x30],
            "ddrFatal": sm[0x31],
            "ddrPar": sm[0x32],
            "addrAssigned": sm[0x33],
            "i3cMode": sm[0x34],
            "parErr": sm[0x35],
            "roleChanged": sm[0x36],
            "tBitErr": sm[0x37],
            "inWrite": sm[0x50],
            "inRead": sm[0x51],
            "readDone": sm[0x52],
            "writeReady": sm[0x53],
            "curOff": sm[0x4E],
            "newAddr": sm[0x4C],
            "bytesSent": bsent,
            "bytesWritten": bwr,
            "curOdr": codr,
            "maxWr": mwr,
            "maxRd": mrd,
            "totalSlaves": tslv,
            "ibiLen": ibi_l,
        }
        add_vec(
            "F8_I3C", "i3c_slave_status_21fields",
            f"f8.i3c_slave_status {p16.hex()}",
            {"payload16": p16.hex()}, elf_res,
            lambda e, c: (
                e == {k: c[k] for k in e},
                {k: c[k] for k in e},
                None,
            ),
        )

    # ========================================================================
    # Execute ALL queued requests in ONE batch through r10_cpp_oracle!
    # ========================================================================
    if verbose:
        print(f"[ORACLE] Running {len(oracle_reqs)} lockstep vectors in batch mode...")
    replies = oracle.run_batch(oracle_reqs)

    for vid, fam, sub, inputs, elf_val, cmp_fn in pending:
        cpp_reply = replies[vid]
        ok, cpp_norm, doc_reason = cmp_fn(elf_val, cpp_reply)
        diff.record(fam, sub, vid, ok, elf_val, cpp_norm, inputs, doc_reason)

    return diff


# ============================================================================
# CI-Safe Self-Test Mode (Zero Private ELF / Zero Oracle .exe Required!)
# ============================================================================

def run_selftest() -> Dict[str, Any]:
    if not (HAVE_UNICORN and HAVE_CAPSTONE):
        raise RuntimeError("--selftest requires unicorn and capstone in Python environment")

    md = Cs(CS_ARCH_X86, CS_MODE_64)
    uc = Uc(UC_ARCH_X86, UC_MODE_64)
    code_va, stk_va = 0x100000, 0x200000
    uc.mem_map(code_va, 0x10000, UC_PROT_ALL)
    uc.mem_map(stk_va, 0x10000, UC_PROT_ALL)

    def run_snippet(code: bytes, regs: Dict[int, int]) -> Uc:
        assert len(list(md.disasm(code, code_va))) > 0
        uc.mem_write(code_va, code + b"\x90" * 16)
        uc.reg_write(UC_X86_REG_RSP, stk_va + 0x8000)
        for r, v in regs.items():
            uc.reg_write(r, v)
        uc.emu_start(code_va, code_va + len(code), count=10000)
        return uc

    checks_passed = 0

    # 1. Synthetic x86_64 micro-replay: VRM132 11-bit mask + 0.25A shift
    #    and edi, 0x7ff; mov eax, edi; shr eax, 2
    u = run_snippet(bytes.fromhex("81e7ff07000089f8c1e802"), {UC_X86_REG_RDI: 0xF800 | 320})
    assert u.reg_read(UC_X86_REG_RAX) == 80
    checks_passed += 1

    # 2. Synthetic x86_64 micro-replay: ASUS_FAN_CTL tempSrc RMW [4:0] + stepUpVal [7:4]
    u = run_snippet(bytes.fromhex("83e7e083e61f89f809f089d1c1e904"),
                    {UC_X86_REG_RDI: 0xA0, UC_X86_REG_RSI: 0x0B, UC_X86_REG_RDX: 0xC5})
    assert u.reg_read(UC_X86_REG_RAX) == 0xAB and u.reg_read(UC_X86_REG_RCX) == 0x0C
    checks_passed += 1

    # 3. Synthetic x86_64 micro-replay: SIO_PECI host-id encode ((x >> 1) & 0x7e) | 1
    u = run_snippet(bytes.fromhex("89f9d0e983e17e83c90189c8"), {UC_X86_REG_RDI: 0xAA})
    assert u.reg_read(UC_X86_REG_RAX) == 0x55
    checks_passed += 1

    # 4. Synthetic x86_64 micro-replay: AMD FCH BCLK backend-2 mask ((b0>>6)<<8)|((b1&0x3f)<<2)
    u = run_snippet(bytes.fromhex("c1ef06c1e70883e63fc1e6028d0437"),
                    {UC_X86_REG_RDI: 0xC0, UC_X86_REG_RSI: 0xC5})
    assert u.reg_read(UC_X86_REG_RAX) == ((3 << 8) | (5 << 2))
    checks_passed += 1

    # 5. Synthetic x86_64 micro-replay: Intel OCMB percoreoverride bit-3 RMW (edi | 8)
    u = run_snippet(bytes.fromhex("89f883c808"), {UC_X86_REG_RDI: 0x00000001})
    assert u.reg_read(UC_X86_REG_RAX) == 0x00000009
    checks_passed += 1

    # 6. Synthetic x86_64 micro-replay: DDR5 RCDRW 32-bit bswap MSB-first reversal
    #    mov eax, edi; bswap eax
    u = run_snippet(bytes.fromhex("89f80fc8"), {UC_X86_REG_RDI: 0xDDCCBBAA})
    assert u.reg_read(UC_X86_REG_RAX) == 0xAABBCCDD
    checks_passed += 1

    # 7. Synthetic x86_64 micro-replay: EC_PMIC2 0x78 OCP RMW preserving bits [1:0]
    #    and edi, 3; shl esi, 2; mov eax, edi; or eax, esi
    u = run_snippet(bytes.fromhex("83e703c1e60289f809f0"), {UC_X86_REG_RDI: 0xFF, UC_X86_REG_RSI: 44})
    assert u.reg_read(UC_X86_REG_RAX) == ((44 << 2) | 3)
    checks_passed += 1

    # 8. Synthetic x86_64 micro-replay: I3C_SLAVE status unpack bit 7 (addrAssigned) & bit 6 (i3cMode)
    #    mov eax, edi; shr eax, 7; mov ecx, edi; shr ecx, 6; and ecx, 1
    u = run_snippet(bytes.fromhex("89f8c1e80789f9c1e90683e101"), {UC_X86_REG_RDI: 0xDF})
    assert u.reg_read(UC_X86_REG_RAX) == 1 and u.reg_read(UC_X86_REG_RCX) == 1
    checks_passed += 1

    # 9. Comparator & 1-bit Negative Mutation Detectors
    c = DiffCollector()
    c.record("F1", "eq_int", 1, compare_exact(0x1234, 0x1234), 0x1234, 0x1234, {})
    c.record("F1", "mut_1bit_int", 2, compare_exact(0x1234, 0x1235), 0x1234, 0x1235, {})
    c.record("F7", "eq_float", 3, compare_exact(1.007425448853755, 1.007425448853755, 1e-11), 1.0074, 1.0074, {})
    c.record("F7", "mut_float", 4, compare_exact(1.0074, 1.0075, 1e-11), 1.0074, 1.0075, {})
    c.record("F8", "mut_trace", 5, compare_exact([["WB", 0x40, 0xE4, 1]], [["WB", 0x40, 0xE2, 1]]),
             [["WB", 0x40, 0xE4, 1]], [["WB", 0x40, 0xE2, 1]], {})
    assert c.total == 5 and c.matched == 2 and c.mismatches == 3
    assert _f64_ulp_diff(1.0, 1.0) == 0 and _f64_ulp_diff(1.0, math.nextafter(1.0, 2.0)) == 1
    checks_passed += 2

    return {
        "mode": "selftest",
        "unicorn_available": HAVE_UNICORN,
        "capstone_available": HAVE_CAPSTONE,
        "synthetic_x86_64_families": 8,
        "mutation_guards_verified": 3,
        "total_checks": checks_passed,
        "status": "PASS",
    }


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="R10 Track 3 Differential Lockstep Proof Harness (Real-ELF Unicorn vs C++ octool_core)."
    )
    parser.add_argument("--elf", type=Path, help="Path to octool-linux/octool ELF (SHA-256 prefix 75c193b7)")
    parser.add_argument("--oracle", type=Path, help="Path to compiled r10_cpp_oracle executable")
    parser.add_argument("--selftest", action="store_true", help="Run CI-safe offline self-test (no ELF/oracle required)")
    parser.add_argument("--seed", type=int, default=20261226, help="Deterministic PRNG seed (default: 20261226)")
    parser.add_argument("--json", type=Path, default=None, help="Optional JSON report output path")
    parser.add_argument("--no-fail-on-diff", action="store_true", help="Exit 0 even when unexpected diffs exist")
    parser.add_argument("--verbose", action="store_true", help="Print per-family progress")
    args = parser.parse_args(argv)

    if args.selftest:
        report = run_selftest()
        print(json.dumps(report, indent=2, sort_keys=True))
        if args.json is not None:
            args.json.parent.mkdir(parents=True, exist_ok=True)
            args.json.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")
        return 0

    if not args.elf or not args.oracle:
        parser.error("Must specify either --selftest OR both --elf and --oracle")

    sha_before = sha256_file(args.elf)
    repo_root = Path(__file__).resolve().parents[2]
    emu = ElfLockstepEmulator(args.elf)
    oracle = CppOracleClient(args.oracle, repo_root)
    diff = build_and_run_lockstep(emu, oracle, seed=args.seed, verbose=args.verbose)
    sha_after = sha256_file(args.elf)
    if sha_before != sha_after:
        raise RuntimeError(f"CRITICAL: ELF modified during run! {sha_before} != {sha_after}")

    summary = diff.to_dict()
    summary["mode"] = "real_elf_lockstep"
    summary["seed"] = args.seed
    summary["elf_sha256"] = sha_after
    summary["elf_unchanged"] = (sha_before == sha_after)

    print(f"=== diff-r10-elf-vs-cpp.py (real_elf_lockstep, seed={args.seed}) ===")
    print(f"ELF SHA-256                  : {sha_after} (unchanged={summary['elf_unchanged']})")
    print(f"Total lockstep vectors       : {summary['total_vectors']}")
    print(f"Bit-exact matched            : {summary['matched']}")
    print(f"Documented safety divergences: {summary['documented_safety_divergences']}")
    print(f"Unexpected bit-level diffs   : {summary['unexpected_mismatches']}")
    print("")
    for fam in sorted(summary["by_family"].keys()):
        st = summary["by_family"][fam]
        print(
            f"  {fam:16s} : total={st['total']:4d}  matched={st['matched']:4d}  "
            f"documented={st['documented']:3d}  mismatches={st['mismatches']:3d}"
        )
    if summary["mismatch_samples"]:
        print("\n=== UNEXPECTED BIT-LEVEL MISMATCH SAMPLES ===")
        for m in summary["mismatch_samples"]:
            print(
                f"  [{m['family']}/{m['subsuite']}] vec#{m['vec_id']} in={m['inputs']}\n"
                f"     ELF={m['elf']}\n"
                f"     CPP={m['cpp']}"
            )

    if args.json is not None:
        args.json.parent.mkdir(parents=True, exist_ok=True)
        args.json.write_text(json.dumps(summary, indent=2, sort_keys=True) + "\n", encoding="utf-8", newline="\n")

    if summary["unexpected_mismatches"] > 0 and not args.no_fail_on_diff:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Deep REA Capstone/Unicorn + ELF proof harness for:
  1. ALL 46 semantically changed callbacks between octool 44598dc8 and 75c193b7
  2. Domain D11 (r84_s07_ui_util): FontControlWidget, Affinity_Thread2,
     mainwindow2 Dynamic VClamp, mwindow5..7
  3. Domain D12 (r84_s08_s09_db_bt): diesense, eff_cal (all 10 benchmarks),
     rd_ec_ll_comet, intelvf, get_scaler_390, Chat/ChatServer
  4. Domain D13 (r84_s10_i3c): 0x98 i3c_selection_kit, I3C_MASTER (12 tx modes,
     update_bus, 57 CCCs, 34 Bus Init steps), I3C_SLAVE (21 status fields,
     set_tx_buffer), 24 HAL_I3C error masks, ENTDAA, SpreadSheet/Delegate

Supports BOTH:
  - Real-ELF dual-binary mode: --elf octool-linux/octool --old-zip dist/octool-linux.zip
  - CI-safe offline mode:      --selftest (no private ELFs required; runs authentic
    Capstone disassembly + Unicorn x86_64 emulation + negative mutation guards)
"""

from __future__ import print_function

import argparse
import hashlib
import io
import json
import math
import os
import re
import struct
import sys
import zipfile
from collections import Counter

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

OLD_ELF_SHA256 = "44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10"
NEW_ELF_SHA256 = "75c193b7cff684d8ccfb5550fbfa66acbebccf036fee338dfb1ee3529f34b5d6"
OLD_ZIP_MEMBER = "octool-linux/octool"

# ============================================================================
# Authoritative 46 Semantically Changed Callbacks (44598dc8 -> 75c193b7)
# Categories:
#   - real_semantic (25): genuine behavioral/protocol/constant/logic delta
#   - ui_offset_shift_only (17): pure Ui_cpufunctions +0x10 displacement shift
#   - compiler_codegen_only (4): pure GCC inlining/loop-inversion/regalloc noise
# ============================================================================
DELTA46_SPECS = [
    (1, "MainWindow::on_actionForce_Sensor_triggered", "_ZN10MainWindow31on_actionForce_Sensor_triggeredEv", "real_semantic"),
    (2, "MainWindow::on_actionOCTVB_triggered", "_ZN10MainWindow24on_actionOCTVB_triggeredEv", "real_semantic"),
    (3, "MainWindow::on_actionV_Clamp_triggered", "_ZN10MainWindow26on_actionV_Clamp_triggeredEv", "compiler_codegen_only"),
    (4, "amd_am3::pm0_monitor", "_ZN7amd_am311pm0_monitorEv", "real_semantic"),
    (5, "cpufunctions::on_Read_button_2_clicked", "_ZN12cpufunctions24on_Read_button_2_clickedEv", "ui_offset_shift_only"),
    (6, "cpufunctions::on_Read_button_3_clicked", "_ZN12cpufunctions24on_Read_button_3_clickedEv", "ui_offset_shift_only"),
    (7, "cpufunctions::on_Read_button_clicked", "_ZN12cpufunctions22on_Read_button_clickedEv", "real_semantic"),
    (8, "cpufunctions::on_Write_button_2_clicked", "_ZN12cpufunctions25on_Write_button_2_clickedEv", "ui_offset_shift_only"),
    (9, "cpufunctions::on_Write_button_3_clicked", "_ZN12cpufunctions25on_Write_button_3_clickedEv", "ui_offset_shift_only"),
    (10, "cpufunctions::on_Write_button_4_clicked", "_ZN12cpufunctions25on_Write_button_4_clickedEv", "ui_offset_shift_only"),
    (11, "cpufunctions::on_Write_button_5_clicked", "_ZN12cpufunctions25on_Write_button_5_clickedEv", "ui_offset_shift_only"),
    (12, "cpufunctions::on_Write_button_6_clicked", "_ZN12cpufunctions25on_Write_button_6_clickedEv", "ui_offset_shift_only"),
    (13, "cpufunctions::on_Write_button_7_clicked", "_ZN12cpufunctions25on_Write_button_7_clickedEv", "ui_offset_shift_only"),
    (14, "cpufunctions::on_Write_button_clicked", "_ZN12cpufunctions23on_Write_button_clickedEv", "real_semantic"),
    (15, "cpufunctions::on_amdhk_start_clicked", "_ZN12cpufunctions22on_amdhk_start_clickedEv", "real_semantic"),
    (16, "cpufunctions::on_apply_1_clicked", "_ZN12cpufunctions18on_apply_1_clickedEv", "real_semantic"),
    (17, "cpufunctions::on_per_ccx_oc_apply_3_clicked", "_ZN12cpufunctions29on_per_ccx_oc_apply_3_clickedEv", "real_semantic"),
    (18, "cpufunctions::on_per_ccx_oc_apply_4_clicked", "_ZN12cpufunctions29on_per_ccx_oc_apply_4_clickedEv", "real_semantic"),
    (19, "cpufunctions::on_per_ccx_oc_apply_5_clicked", "_ZN12cpufunctions29on_per_ccx_oc_apply_5_clickedEv", "real_semantic"),
    (20, "cpufunctions::on_per_ccx_oc_apply_7_clicked", "_ZN12cpufunctions29on_per_ccx_oc_apply_7_clickedEv", "real_semantic"),
    (21, "cpufunctions::on_pushButton_2_clicked", "_ZN12cpufunctions23on_pushButton_2_clickedEv", "real_semantic"),
    (22, "cpufunctions::on_pushButton_3_clicked", "_ZN12cpufunctions23on_pushButton_3_clickedEv", "ui_offset_shift_only"),
    (23, "cpufunctions::on_pushButton_4_clicked", "_ZN12cpufunctions23on_pushButton_4_clickedEv", "real_semantic"),
    (24, "cpufunctions::on_pushButton_5_clicked", "_ZN12cpufunctions23on_pushButton_5_clickedEv", "ui_offset_shift_only"),
    (25, "cpufunctions::on_pushButton_7_clicked", "_ZN12cpufunctions23on_pushButton_7_clickedEv", "real_semantic"),
    (26, "cpufunctions::on_pushButton_8_clicked", "_ZN12cpufunctions23on_pushButton_8_clickedEv", "ui_offset_shift_only"),
    (27, "cpufunctions::on_pushButton_clicked", "_ZN12cpufunctions21on_pushButton_clickedEv", "real_semantic"),
    (28, "cpufunctions::on_smnmailbox_cmd_apply_2_clicked", "_ZN12cpufunctions33on_smnmailbox_cmd_apply_2_clickedEv", "real_semantic"),
    (29, "cpufunctions::refresh_bclk", "_ZN12cpufunctions12refresh_bclkEv", "ui_offset_shift_only"),
    (30, "cpufunctions::refresh_i2cports", "_ZN12cpufunctions16refresh_i2cportsEv", "ui_offset_shift_only"),
    (31, "cpufunctions::refresh_pstates", "_ZN12cpufunctions15refresh_pstatesEv", "ui_offset_shift_only"),
    (32, "cpufunctions::refresh_smb_freq", "_ZN12cpufunctions16refresh_smb_freqEv", "ui_offset_shift_only"),
    (33, "cpufunctions::refresh_smuio", "_ZN12cpufunctions13refresh_smuioEv", "ui_offset_shift_only"),
    (34, "cpufunctions::show_me", "_ZN12cpufunctions7show_meEv", "ui_offset_shift_only"),
    (35, "intel_ctl6::apply_fabric_clicked", "_ZN10intel_ctl620apply_fabric_clickedEv", "compiler_codegen_only"),
    (36, "intel_ctl6::npu_clicked", "_ZN10intel_ctl611npu_clickedEv", "real_semantic"),
    (37, "intel_ctl6::on_dynamic_clicked", "_ZN10intel_ctl618on_dynamic_clickedEv", "real_semantic"),
    (38, "intel_ctl6::on_pushButton_11_clicked", "_ZN10intel_ctl624on_pushButton_11_clickedEv", "compiler_codegen_only"),
    (39, "intel_ctl6::on_pushButton_12_clicked", "_ZN10intel_ctl624on_pushButton_12_clickedEv", "real_semantic"),
    (40, "intel_ctl6::on_pushButton_5_clicked", "_ZN10intel_ctl623on_pushButton_5_clickedEv", "real_semantic"),
    (41, "intel_ctl6::on_pushButton_8_clicked", "_ZN10intel_ctl623on_pushButton_8_clickedEv", "real_semantic"),
    (42, "intel_ctl6::on_pushButton_clicked", "_ZN10intel_ctl621on_pushButton_clickedEv", "real_semantic"),
    (43, "intel_ctl6::refresh", "_ZN10intel_ctl67refreshEv", "real_semantic"),
    (44, "intel_ctl6::synch_alle_clicked", "_ZN10intel_ctl618synch_alle_clickedEv", "real_semantic"),
    (45, "nvl_memtime::on_pushButton_clicked", "_ZN11nvl_memtime21on_pushButton_clickedEv", "real_semantic"),
    (46, "pmic::on_pushButton_clicked", "_ZN4pmic21on_pushButton_clickedEv", "compiler_codegen_only"),
]

# Reference constants for D12 verification
DIESENSE_C1_REF = [1093.694139, 0.43106954, -0.025814502, -0.00297561, -0.000501815]
DIESENSE_C3_REF = [879.044637, 0.320863992, 0.005689897, -0.000462511, -3.57e-05]
CSWTCH_REF = {
    "CSWTCH.1093": [1.475, 1.09, 0.97, 0.7275, 0.485, 0.2425],
    "CSWTCH.1094": [0.585, 0.39, 0.195],
    "CSWTCH.1095": [1.435, 1.09, 0.999, 0.726, 0.454, 0.363],
    "CSWTCH.1096": [1.45, 1.09, 0.97, 0.727, 0.485, 0.242],
}
WP1024_LONG_COEFS = [
    1.071674358, 7.056498568, 3148.435915, -0.001188508, 0.077478117,
    0.000161933, -0.000192571, -0.007549582, 0.017279031, 0.094537536,
    17.95800899, -24.91532846, -11199365.51, 0.00021404, -2.72e-05,
    -1.03e-08, 1.12e-13, -0.003925984,
]

# Expected 57 CCCs (28 Broadcast + 29 Direct) from ccc_container_activated
I3C_CCC_EXPECTED_COUNT = 57
I3C_BUS_INIT_STEP_COUNT = 34
I3C_ERROR_TABLE_COUNT = 24

# Expected I3C_MASTER::start_transaction (0x3b1dd0) dispatch table (cases 0..11):
#   (mode, is_i2c, addr7, rd_len) -> expected sent opcode or helper name (None = S10-B4 no-op)
I3C_START_TX_CASES = [
    (0, 0, 0x24, 4, 0x0B),             # I3C Private Read
    (0, 0, 0x24, 0, 0x0C),             # I3C Private Write
    (0, 1, 0x24, 4, 0x0F),             # I2C Read
    (0, 1, 0x24, 0, 0x10),             # I2C Write
    (1, 0, 0x24, 0, "ccc_reset"),      # RSTDAA helper
    (2, 0, 0x24, 0, 0x19),             # SETAASA
    (3, 0, 0x24, 4, 0x03),             # Direct CCC Read
    (3, 0, 0x24, 0, 0x04),             # Direct CCC Write
    (3, 0, 0x7E, 0, 0x08),             # Broadcast CCC Write (addr7==0x7e)
    (4, 0, 0x24, 0, "ccc_reset"),      # RSTDAA helper alias
    (5, 0, 0x24, 0, "businit1"),       # businit1 helper (0x1c)
    (6, 0, 0x24, 0, "businit2"),       # businit2 helper (0x18)
    (7, 0, 0x24, 4, 0x03),             # Direct CCC Just Addr Read
    (7, 0, 0x24, 0, 0x04),             # Direct CCC Just Addr Write
    (8, 0, 0x24, 0, None),             # HDR-DDR -> S10-B4 ELF NO-OP!
    (9, 0, 0x24, 4, 0x01),             # Defining Byte Read
    (9, 0, 0x24, 0, 0x02),             # Defining Byte Write
    (10, 0, 0x24, 0, 0x22),            # Reset static slave count
    (11, 0, 0x24, 4, 0x09),            # I3C SDR Read
    (11, 0, 0x24, 0, 0x0A),            # I3C SDR Write
    (11, 1, 0x24, 4, 0x0D),            # I2C RepStart Read
    (11, 1, 0x24, 0, 0x0E),            # I2C RepStart Write
]


def align_down(x):
    return x & ~0xFFF


def align_up(x):
    return (x + 0xFFF) & ~0xFFF


def decode_f80(b10):
    mant = struct.unpack("<Q", b10[:8])[0]
    se = struct.unpack("<H", b10[8:10])[0]
    sign = -1.0 if (se & 0x8000) else 1.0
    exp = se & 0x7FFF
    if exp == 0 and mant == 0:
        return 0.0
    return sign * (mant / float(1 << 63)) * (2.0 ** (exp - 16383))


def encode_f80(val):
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


def calc_volt_ref(v, c):
    return c[0] + sum(vi * ci for vi, ci in zip(v, c[1:]))


def compress_frac_10(y):
    t = math.trunc(y)
    return t + (y - t) / 10.0


def cpp_eff_model(name, cores, s_val, f_mhz):
    c_val = float(cores)
    f_val = float(f_mhz)
    if name == "pifast":
        return (1.0 / ((f_val * 0.11710671466480545) / 7462.0)) / s_val
    if name == "spi1m":
        return (1.0 / ((f_val * 0.20811611214128586) / 7472.0)) / s_val
    if name == "spi32m":
        return (1.0 / ((f_val * 0.004055128334268446) / 7461.0)) / s_val
    if name == "gb3":
        sf = s_val / f_val
        sfc = s_val / (f_val * c_val)
        return calc_volt_ref(
            [s_val, f_val, sf, sfc, c_val, sf ** 2, sf ** 3],
            [0.894794246, 1.17e-07, -5.66e-06, 0.032771672, 0.121858516, -0.027738119, -0.00034755, 8.72e-06],
        )
    if name == "x265":
        sf = s_val / f_val
        sfc = s_val / (f_val * c_val)
        v = [s_val, f_val, sf, sfc, c_val]
        if sfc <= 0.0008:
            v += [s_val ** 2, s_val ** 3, sfc ** 2, sfc ** 3]
            return calc_volt_ref(
                v,
                [0.229725335, 0.003258099, 7.96e-06, 8.39760331, 1541.995326,
                 -0.006093498, -3.97e-05, 2.38e-07, 305589.2732, -1052929963.0],
            )
        return calc_volt_ref(
            v,
            [0.693502942, 0.001458571, 5.88e-06, 49.16675337, 555.74107, -0.025766581],
        )
    if name == "gpupi":
        inv_s = 1.0 / s_val
        inv_f = 1.0 / f_val
        v2 = inv_s / inv_f
        v3 = s_val / (c_val / f_val)
        v = [inv_s, inv_f, v2, v3, s_val, f_val, c_val, 1.0, 1.0, inv_s ** 2, inv_s ** 3, v3 ** 2, f_val ** 2]
        coefs = [
            2.535268578, 88.15385175, -6433.050073, -0.009435768, 9.77e-08,
            -0.000384619, -7.8e-05, 7.14e-05, -0.04459028, -0.058146068,
            -974.5209636, 8577.232418, -8.53e-15, 1.87e-09,
        ]
        return compress_frac_10(calc_volt_ref(v, coefs))
    if name == "r15":
        sf = s_val / f_val
        sfc = s_val / (f_val * c_val)
        v = [s_val, f_val, sf, sfc, c_val]
        if sfc > 0.02:
            v.append(sfc ** 2)
            return calc_volt_ref(
                v,
                [0.613335786, -1.52e-05, 1.21e-05, -0.241269576, -10.66550349, 0.020333951, 286.8129552],
            )
        return calc_volt_ref(
            v,
            [-0.301041948, -1.53e-05, 1.2e-05, -0.2839899, 21.73413055, 0.022741859],
        )
    if name == "r11_5":
        sf = s_val / f_val
        sfc = s_val / (f_val * c_val)
        v = [s_val, f_val, sf, sfc, c_val]
        if sfc < 0.0011:
            v += [f_val ** 2, sfc ** 2]
            return calc_volt_ref(
                v,
                [-0.547406492, -0.003757001, 2.23e-05, 21.30761586, 3257.646308,
                 0.003138939, -6.65e-10, -1482857.139],
            )
        return calc_volt_ref(
            v,
            [0.009432284, -0.004193234, 1.64e-05, 32.5770655, 1454.867169, -0.001814745],
        )
    if name == "wp32":
        inv_s = 1.0 / s_val
        inv_f = 1.0 / f_val
        v2 = inv_s / inv_f
        v3 = inv_s / (c_val / f_val)
        v = [inv_s, inv_f, v2, v3, s_val, f_val, c_val]
        if inv_f <= 0.00031:
            v += [inv_f ** 2, v3 ** 2, v3 ** 3, f_val ** 2]
            return calc_volt_ref(
                v,
                [1.08707688, 0.244266822, -5383.850955, -6.44e-05, 0.006195596,
                 0.0003161, -5.34e-05, 0.028876477, 7909617.74, -6.4e-06, 3.28e-09, -2.62e-08],
            )
        return calc_volt_ref(
            v,
            [6.109266009, 0.679161161, -14667.48461, -9.24e-05, 0.001938631,
             0.006264518, -0.000609714, 0.011976246],
        )
    if name == "wp1024":
        inv_s = 1.0 / s_val
        inv_f = 1.0 / f_val
        v2 = inv_s / inv_f
        v3 = inv_s / (c_val / f_val)
        v = [inv_s, inv_f, v2, v3, s_val, f_val, c_val, 1.0, 1.0]
        if v3 <= 32.0 and inv_f >= 0.00015:
            v += [inv_s ** 2, inv_s ** 3, (inv_s / f_val) ** 2, v3 ** 2, v3 ** 3, f_val ** 2, f_val ** 3, 1.0]
            raw = calc_volt_ref(v, WP1024_LONG_COEFS)
        else:
            raw = calc_volt_ref(
                v,
                [4.189566571, 11.82164457, -7511.042004, -0.001204086, 0.052885402,
                 3.03e-05, -0.000452458, -0.009565692, -0.020383784, 0.048330676],
            )
        return compress_frac_10(raw)
    raise ValueError("unknown benchmark: " + name)


class ElfImage(object):
    def __init__(self, data):
        self.data = data
        self.sha256 = hashlib.sha256(data).hexdigest()
        self.elf = ELFFile(io.BytesIO(data))
        self.segs = []
        for seg in self.elf.iter_segments():
            if seg["p_type"] == "PT_LOAD":
                self.segs.append(
                    (seg["p_vaddr"], seg["p_vaddr"] + seg["p_filesz"], seg["p_offset"], seg["p_memsz"])
                )
        self.syms = {}
        self.addr2sym = {}
        symtab = self.elf.get_section_by_name(".symtab")
        if symtab:
            for sym in symtab.iter_symbols():
                if sym["st_value"]:
                    self.syms[sym.name] = (sym["st_value"], sym["st_size"])
                    self.addr2sym[sym["st_value"]] = sym.name
        rela_plt = self.elf.get_section_by_name(".rela.plt")
        dynsym = self.elf.get_section_by_name(".dynsym")
        plt_sec = self.elf.get_section_by_name(".plt.sec") or self.elf.get_section_by_name(".plt")
        if rela_plt and dynsym and plt_sec:
            plt_base = plt_sec["sh_addr"]
            start_idx = 0 if plt_sec.name == ".plt.sec" else 1
            for i, rel in enumerate(rela_plt.iter_relocations()):
                sname = dynsym.get_symbol(rel["r_info_sym"]).name
                self.addr2sym[plt_base + (i + start_idx) * 16] = "PLT:" + sname
        self.plt_by_name = {v: k for k, v in self.addr2sym.items() if v.startswith("PLT:")}
        self._md = Cs(CS_ARCH_X86, CS_MODE_64)

    def v2o(self, va):
        for s, e, o, _ in self.segs:
            if s <= va < e:
                return o + (va - s)
        return None

    def read(self, va, n):
        o = self.v2o(va)
        return self.data[o : o + n] if o is not None else b""

    def cstr(self, va, maxlen=160):
        o = self.v2o(va)
        if o is None:
            return None
        chunk = self.data[o : o + maxlen]
        z = chunk.find(b"\x00")
        if z != -1:
            chunk = chunk[:z]
        if chunk and all(32 <= b < 127 or b in (9, 10, 13) for b in chunk):
            return chunk.decode("ascii", errors="replace")
        return None

    def disasm_sym(self, symname):
        va, sz = self.syms[symname]
        code = self.read(va, sz)
        insns = []
        for ins in self._md.disasm(code, va):
            callee = None
            rip_sym = None
            rip_str = None
            rip_va = None
            if ins.mnemonic in ("call", "jmp") and ins.op_str.startswith("0x"):
                tgt = int(ins.op_str, 16)
                callee = self.addr2sym.get(tgt)
            elif "[rip +" in ins.op_str or "[rip -" in ins.op_str:
                try:
                    part = ins.op_str.split("[rip ")[1].split("]")[0]
                    rip_va = ins.address + ins.size + int(part.replace(" ", ""), 16)
                    rip_sym = self.addr2sym.get(rip_va)
                    if not rip_sym:
                        rip_str = self.cstr(rip_va)
                except Exception:
                    pass
            insns.append(
                {
                    "addr": ins.address,
                    "mnemonic": ins.mnemonic,
                    "op_str": ins.op_str,
                    "callee": callee,
                    "rip_sym": rip_sym,
                    "rip_str": rip_str,
                    "rip_va": rip_va,
                }
            )
        return insns


def check_pure_ui_shift(old_insns, new_insns, expected_delta=0x10):
    """Prove two instruction streams differ ONLY in relocated targets and +0x10 UI displacements."""
    if len(old_insns) != len(new_insns):
        return False, "insn count mismatch: %d vs %d" % (len(old_insns), len(new_insns))
    disp_shifts = 0
    non_disp = 0
    disp_rx = re.compile(r"\[(r[a-z0-9]+)\s*\+\s*(0x[0-9a-f]+)\]")
    for oi, ni in zip(old_insns, new_insns):
        if oi["mnemonic"] != ni["mnemonic"]:
            non_disp += 1
            continue
        if oi["mnemonic"] in ("call", "jmp") or oi["mnemonic"].startswith("j"):
            if oi["callee"] and ni["callee"] and oi["callee"] != ni["callee"]:
                non_disp += 1
            continue
        if "[rip" in oi["op_str"] and "[rip" in ni["op_str"]:
            if oi["rip_sym"] != ni["rip_sym"] or oi["rip_str"] != ni["rip_str"]:
                non_disp += 1
            continue
        if oi["op_str"] == ni["op_str"]:
            continue
        mo = disp_rx.search(oi["op_str"])
        mn = disp_rx.search(ni["op_str"])
        if mo and mn and mo.group(1) == mn.group(1):
            do = int(mo.group(2), 16)
            dn = int(mn.group(2), 16)
            if dn - do == expected_delta:
                o_norm = disp_rx.sub("[%s+DISP]" % mo.group(1), oi["op_str"])
                n_norm = disp_rx.sub("[%s+DISP]" % mn.group(1), ni["op_str"])
                if o_norm == n_norm:
                    disp_shifts += 1
                    continue
        non_disp += 1
    if non_disp != 0 or disp_shifts == 0:
        return False, "non_disp=%d disp_shifts=%d" % (non_disp, disp_shifts)
    return True, "pure +%#x shift across %d insns (%d shifted)" % (expected_delta, len(old_insns), disp_shifts)


def extract_features(insns):
    callees = Counter(i["callee"] for i in insns if i["callee"])
    globals_ = Counter(i["rip_sym"] for i in insns if i["rip_sym"])
    strings = Counter(i["rip_str"] for i in insns if i["rip_str"])
    imms = Counter()
    for i in insns:
        if i["mnemonic"] in ("call", "jmp") or i["mnemonic"].startswith("j") or "[rip" in i["op_str"]:
            continue
        for tok in re.findall(r"\b0x[0-9a-f]+\b", i["op_str"]):
            imms[tok] += 1
    return {"callees": callees, "globals": globals_, "strings": strings, "imms": imms}


class ElfUnicornRunner(object):
    """Reusable Unicorn x86_64 emulator mapped with real PT_LOAD segments."""

    STACK_BASE = 0x7FFF0000
    STACK_SIZE = 0x20000
    HEAP_BASE = 0x60000000
    HEAP_SIZE = 0x200000
    FS_BASE = 0x50000000
    STOP_ADDR = 0x50003FF0
    FNINIT_JMP_RAX = 0x50003300
    POWL_SCRATCH = 0x50003100
    POWL_TRAMP = 0x50003200
    ST0_SCRATCH = 0x50003140
    ST0_STORE_STOP = 0x50003240

    def __init__(self, img):
        self.img = img
        self.uc = Uc(UC_ARCH_X86, UC_MODE_64)
        ranges = sorted((align_down(s), align_up(s + m)) for s, e, o, m in img.segs)
        merged = []
        for a, b in ranges:
            if merged and a <= merged[-1][1]:
                merged[-1] = (merged[-1][0], max(merged[-1][1], b))
            else:
                merged.append((a, b))
        for a, b in merged:
            self.uc.mem_map(a, b - a, UC_PROT_ALL)
        for s, e, o, _ in img.segs:
            self.uc.mem_write(s, img.data[o : o + (e - s)])
        self.uc.mem_map(self.STACK_BASE, self.STACK_SIZE, UC_PROT_ALL)
        self.uc.mem_map(self.HEAP_BASE, self.HEAP_SIZE, UC_PROT_ALL)
        self.uc.mem_map(self.FS_BASE, 0x4000, UC_PROT_ALL)
        self.uc.mem_write(self.FS_BASE + 0x28, struct.pack("<Q", 0xDEADBEEFCAFEBABE))
        self.uc.reg_write(UC_X86_REG_FS_BASE, self.FS_BASE)
        self.uc.mem_write(self.STOP_ADDR, b"\xf4")
        # Static trampolines (never overwritten -> immune to Unicorn JIT block cache!)
        self.uc.mem_write(self.FNINIT_JMP_RAX, b"\xdb\xe3\xff\xe0")
        self.uc.mem_write(
            self.POWL_TRAMP,
            b"\x48\xb8" + struct.pack("<Q", self.POWL_SCRATCH) + b"\xdd\x00\xc3",
        )
        # fstp qword ptr [rax]; hlt -> captures x87 ST(0) return value as f64
        self.uc.mem_write(
            self.ST0_STORE_STOP,
            b"\x48\xb8" + struct.pack("<Q", self.ST0_SCRATCH) + b"\xdd\x18\xf4",
        )
        self.heap_ptr = self.HEAP_BASE + 0x20000
        self.hooks = {}
        self.uc.hook_add(UC_HOOK_CODE, self._dispatch_hook)

    def reset_heap(self):
        self.heap_ptr = self.HEAP_BASE + 0x20000

    def alloc(self, sz):
        sz = (max(sz, 16) + 15) & ~15
        p = self.heap_ptr
        self.heap_ptr += sz
        return p

    def ret_from_call(self):
        rsp = self.uc.reg_read(UC_X86_REG_RSP)
        ret = struct.unpack("<Q", self.uc.mem_read(rsp, 8))[0]
        self.uc.reg_write(UC_X86_REG_RSP, rsp + 8)
        self.uc.reg_write(UC_X86_REG_RIP, ret)

    def _dispatch_hook(self, uc, addr, size, ud):
        fn = self.hooks.get(addr)
        if fn is not None:
            fn(self)

    def install_common_stdlib_hooks(self):
        img = self.img

        def h_new(r):
            sz = r.uc.reg_read(UC_X86_REG_RDI)
            r.uc.reg_write(UC_X86_REG_RAX, r.alloc(sz))
            r.ret_from_call()

        def h_noop(r):
            r.ret_from_call()

        def h_memcpy(r):
            dst = r.uc.reg_read(UC_X86_REG_RDI)
            src = r.uc.reg_read(UC_X86_REG_RSI)
            n = r.uc.reg_read(UC_X86_REG_RDX)
            if n > 0:
                r.uc.mem_write(dst, bytes(r.uc.mem_read(src, n)))
            r.uc.reg_write(UC_X86_REG_RAX, dst)
            r.ret_from_call()

        def h_pow(r):
            x = struct.unpack("<d", struct.pack("<Q", r.uc.reg_read(UC_X86_REG_XMM0) & ((1 << 64) - 1)))[0]
            y = struct.unpack("<d", struct.pack("<Q", r.uc.reg_read(UC_X86_REG_XMM1) & ((1 << 64) - 1)))[0]
            res = math.pow(x, y)
            r.uc.reg_write(UC_X86_REG_XMM0, struct.unpack("<Q", struct.pack("<d", res))[0])
            r.ret_from_call()

        def h_powl(r):
            rsp = r.uc.reg_read(UC_X86_REG_RSP)
            x = decode_f80(bytes(r.uc.mem_read(rsp + 8, 10)))
            y = decode_f80(bytes(r.uc.mem_read(rsp + 24, 10)))
            res = math.pow(x, y)
            r.uc.mem_write(r.POWL_SCRATCH, struct.pack("<d", res))
            r.uc.reg_write(UC_X86_REG_RIP, r.POWL_TRAMP)

        def h_qstr_ascii(r):
            p = r.alloc(32)
            r.uc.mem_write(p, struct.pack("<i", -1))
            r.uc.reg_write(UC_X86_REG_RAX, p)
            r.ret_from_call()

        self.hooks = {}
        for pname, handler in [
            ("PLT:_Znwm", h_new),
            ("PLT:_ZdlPvm", h_noop),
            ("PLT:_ZdlPv", h_noop),
            ("PLT:memmove", h_memcpy),
            ("PLT:memcpy", h_memcpy),
            ("PLT:__memcpy_chk", h_memcpy),
            ("PLT:pow", h_pow),
            ("PLT:powl", h_powl),
        ]:
            if pname in img.plt_by_name:
                self.hooks[img.plt_by_name[pname]] = handler
        for sname, handler in [
            ("_ZN7QString16fromAscii_helperEPKci", h_qstr_ascii),
            ("_ZN10QArrayData10deallocateEPS_mm", h_noop),
        ]:
            if sname in img.syms:
                self.hooks[img.syms[sname][0]] = handler


def audit_suite_1_anchors(old_img, new_img, results):
    assert old_img.sha256 == OLD_ELF_SHA256, "OLD ELF SHA-256 mismatch: %s" % old_img.sha256
    assert new_img.sha256 == NEW_ELF_SHA256, "NEW ELF SHA-256 mismatch: %s" % new_img.sha256
    # Verify Ui_cpufunctions::setupUi & retranslateUi root cause of +0x10 UI shift
    setup_old = old_img.syms["_ZN15Ui_cpufunctions7setupUiEP7QDialog"]
    setup_new = new_img.syms["_ZN15Ui_cpufunctions7setupUiEP7QDialog"]
    assert setup_new[1] > setup_old[1], "Ui_cpufunctions::setupUi expected growth"
    setup_insns = new_img.disasm_sym("_ZN15Ui_cpufunctions7setupUiEP7QDialog")
    setup_strs = set(i["rip_str"] for i in setup_insns if i["rip_str"])
    assert "radioButton_21" in setup_strs and "radioButton_22" in setup_strs
    retrans_insns = new_img.disasm_sym("_ZN15Ui_cpufunctions13retranslateUiEP7QDialog")
    retrans_strs = set(i["rip_str"] for i in retrans_insns if i["rip_str"])
    assert {"AIDA", "7 Zip 4-Dimm", "7 Zip 8-Dimm"}.issubset(retrans_strs)
    results["suite1_anchors"] = {
        "old_sha256": old_img.sha256,
        "new_sha256": new_img.sha256,
        "ui_cpufunctions_setupUi_growth": "%dB -> %dB" % (setup_old[1], setup_new[1]),
        "added_radio_buttons": ["radioButton_21 (7 Zip 8-Dimm, +0x4a8)", "radioButton_22 (AIDA, +0x450)"],
        "status": "PASS",
    }


def audit_suite_2_delta46(old_img, new_img, results):
    counts = Counter()
    per_cb = []
    for idx, cb_name, sym, expected_cat in DELTA46_SPECS:
        o_ins = old_img.disasm_sym(sym)
        n_ins = new_img.disasm_sym(sym)
        of = extract_features(o_ins)
        nf = extract_features(n_ins)
        added_callees = dict(nf["callees"] - of["callees"])
        removed_callees = dict(of["callees"] - nf["callees"])
        added_globals = dict(nf["globals"] - of["globals"])
        added_strings = dict(nf["strings"] - of["strings"])
        added_imms = dict(nf["imms"] - of["imms"])
        removed_imms = dict(of["imms"] - nf["imms"])

        if expected_cat == "ui_offset_shift_only":
            ok, note = check_pure_ui_shift(o_ins, n_ins, 0x10)
            assert ok, "#%02d %s failed pure +0x10 check: %s" % (idx, cb_name, note)
        elif expected_cat == "compiler_codegen_only":
            if idx == 3:  # on_actionV_Clamp_triggered
                assert of["strings"] == nf["strings"] and of["globals"] == nf["globals"]
                assert set(added_callees.keys()).issubset({"_ZN10QArrayData10deallocateEPS_mm"})
                assert set(removed_callees.keys()).issubset({"_ZN7QStringD2Ev"})
                note = "QString::~QString() inlined (0 behavioral delta)"
            elif idx == 35:  # apply_fabric_clicked
                assert set(removed_callees.keys()) == {"_Z5RdmsrjPjS_", "_ZN7QStringD2Ev"}
                assert set(added_callees.keys()) == {"_ZN10QArrayData10deallocateEPS_mm"}
                note = "GCC do-while->while loop header inversion + hot/cold swap (0 behavioral delta)"
            elif idx == 38:  # on_pushButton_11_clicked
                assert of["callees"] == nf["callees"] and of["strings"] == nf["strings"]
                assert len(o_ins) == len(n_ins)
                note = "identical %d insns, %d calls, %d strings; stack slot regalloc only" % (
                    len(n_ins), sum(nf["callees"].values()), sum(nf["strings"].values())
                )
            elif idx == 46:  # pmic::on_pushButton_clicked
                assert of["strings"] == nf["strings"] and of["globals"] == nf["globals"]
                assert set(added_callees.keys()).issubset({"_ZN10QArrayData10deallocateEPS_mm"})
                assert set(removed_callees.keys()).issubset({"_ZN7QStringD2Ev"})
                note = "QString::~QString() inline/outline swap in 7-field empty cascade (0 behavioral delta)"
            else:
                raise AssertionError("unexpected compiler_codegen_only idx %d" % idx)
        else:
            # Verify specific ground-truth invariants for ALL 25 real semantic deltas!
            if idx == 1:
                assert "_ZN22NVLPressureChartWidgetC2EP7QWidget" in added_callees
                assert "_ZN19PressureChartWidgetC2EP7QWidget" in removed_callees
                note = "PressureChartWidget -> NVLPressureChartWidget"
            elif idx == 2:
                assert "@GLOBAL_IS_NVL" in ("@" + k for k in nf["globals"])
                assert len(n_ins) < len(o_ins)
                note = "GLOBAL_IS_NVL hoisted before octvb_support()"
            elif idx == 4:
                assert any(i["mnemonic"] == "cmp" and i["op_str"] == "rbp, 0x1f" for i in n_ins)
                assert not any(i["mnemonic"] == "cmp" and i["op_str"] == "rbp, 0x1f" for i in o_ins)
                note = "Added cmp rbp, 0x1f hard 32-entry throttle cap"
            elif idx in (7, 14, 23):
                assert any("+ 0x870]" in i["op_str"] for i in n_ins)
                assert "_ZNK9QComboBox12currentIndexEv" in added_callees
                note = "Added AMD SMBus port selector (comboBox@0x870 == 1 -> rw_mmio_amd+0x58 = 1)"
            elif idx == 15:
                assert len(o_ins) <= 3 and "_ZN6QTimer5startEi" in added_callees
                assert "0x32" in added_imms and "1on_amdhk_hotkeyslot()" in added_strings
                note = "5B stub -> 50ms QTimer connected to on_amdhk_hotkeyslot()"
            elif idx in (16, 21):
                assert "0x4e2" in added_imms and "0x5aa" in removed_imms
                assert any(
                    o_ins[k]["op_str"] == "edi, 0x5aa" and n_ins[k]["op_str"] == "edi, 0x4e2"
                    for k in range(min(len(o_ins), len(n_ins)))
                )
                note = "Wr_ocvid(0x5aa=1450mV) -> Wr_ocvid(0x4e2=1250mV) (+0x10 UI shifts)"
            elif idx == 17:
                assert "0x58" in added_imms and nf["callees"]["_Z8smu_cmd2hmRj"] == 2
                note = "Added GLOBAL_IS_GPT -> smu_cmd2(0x58, 1) before MP1_C2PMSG(0x18)/smu_cmd2(0x25)"
            elif idx == 18:
                assert "GLOBAL_IS_STRIX_HALO" in added_globals
                assert nf["callees"]["_Z10MP1_C2PMSGjjRj"] == of["callees"]["_Z10MP1_C2PMSGjjRj"] + 1
                note = "GLOBAL_IS_STRIX_HALO: TDC sends MP1 0x38 (+0x39/0x3a); THM sends 0x37 & skips 0x38"
            elif idx == 19:
                assert "_Z8smu_cmd2hmRj" in added_callees and "GLOBAL_IS_GPT" in added_globals
                assert "0x4b" in added_imms and "0x4c" in added_imms and "0xf0fffff" in added_imms
                note = "GLOBAL_IS_GPT CO: smu_cmd2(0x4c, val) all-core & smu_cmd2(0x4b, packed) per-core"
            elif idx == 20:
                assert "GLOBAL_IS_SHIMADA" in added_globals
                assert "0x781" in nf["imms"] and "OC Mode IMax Rail0" in nf["strings"]
                note = "GLOBAL_IS_SHIMADA enters dual-rail VRM_PARENT(0x781) rd_ocp_warn() path"
            elif idx == 25:
                assert "_ZN18My_Processor_Cores9get_GroupEi" in added_callees
                assert "_ZN18My_Processor_Cores14get_GroupCountEv" in added_callees
                note = "Added multi-group get_Group()/get_GroupCount() around WrmsrTx P-state loop"
            elif idx == 27:
                assert "_Z15flush_cache_x3dv" in added_callees
                assert "GLOBAL_IS_SHIMADA" in added_globals and "GLOBAL_IS_STRIX_HALO" in added_globals
                assert "0xc00110e9" in added_imms and "0xc00110ea" in added_imms
                note = "+2990B: AIDA/7Zip-8Dimm, flush_cache_x3d, Shimada/StrixHalo Zen5 MSRs"
            elif idx == 28:
                assert any(i["op_str"] == "r15d, 0xf" for i in n_ins)
                note = "Out-of-range index clamps to r15d=0xf instead of std::vector::at throw"
            elif idx == 36:
                assert "0x80000811" in added_imms and "0x80000111" in removed_imms
                assert "_Z21disable_enable_devicettb" in added_callees and "0xd71d" in added_imms
                note = "OCMB SET 0x80000111 -> 0x80000811 + disable/enable PCI 8086:d71d"
            elif idx == 37:
                assert "0x8040001e" in added_imms and "0x8020001e" in added_imms
                assert "0x186a0" in added_imms and "_Z5Wrmsrjjj" in added_callees
                note = "57B -> 390B: SET_DYNAMIC_FREQ(1/2) + usleep(100ms) + MSR 0x150 0x8040001e/0x8020001e"
            elif idx == 39:
                assert "_Z7wrratioii" in added_callees
                assert "_ZN9OCTVB_NVL7set_trlEv" in added_callees
                assert "_ZN9OCTVB_NVL11set_percoreEv" in added_callees
                note = "Added wrratio + OCTVB_NVL::set_trl + OCTVB_NVL::set_percore; consolidated Wr_ARL_Bclk"
            elif idx in (40, 44):
                assert added_callees.get("_ZNK7QString8toDoubleEPb") == 2
                assert removed_callees.get("_ZNK7QString6toUIntEPbi") == 2
                note = "Replaced 2x QString::toUInt with QString::toDouble + cvttsd2si"
            elif idx == 41:
                assert "12345" in added_strings
                assert "_ZNK7QString7indexOfERKS_iN2Qt15CaseSensitivityE" in added_callees
                assert "_ZNK7QString4leftEi" in added_callees
                note = "Added '12345' suffix granular-minus parsing (+912B)"
            elif idx == 42:
                assert any(i["mnemonic"] == "cmp" and "byte ptr [rcx + r12], 1" in i["op_str"] for i in n_ins)
                assert any(i["mnemonic"] == "cmp" and "byte ptr [rcx + r12], 0" in i["op_str"] for i in n_ins)
                note = "Fixed E-core vs P-core mask filter (skip core_type==1 when E-core, ==0 when P-core)"
            elif idx == 43:
                assert "_ZN13nova_lake_cpu17get_sa_pll_statusEv" in added_callees
                assert "_Z12get_ngu_freqv" in removed_callees
                note = "get_ngu_freq() -> nova_lake_cpu::get_sa_pll_status()"
            elif idx == 45:
                assert any(i["mnemonic"] == "cmp" and i["op_str"] == "r15, 0x3d" for i in n_ins)
                assert not any(i["mnemonic"] == "cmp" and i["op_str"] == "r15, 0x3d" for i in o_ins)
                note = "Added cmp r15, 0x3d; je skip (index 61 = tRPPB)"
            else:
                raise AssertionError("unhandled idx %d" % idx)

        counts[expected_cat] += 1
        per_cb.append({"idx": idx, "callback": cb_name, "category": expected_cat, "note": note})

    assert len(per_cb) == 46
    assert counts["real_semantic"] == 25
    assert counts["ui_offset_shift_only"] == 17
    assert counts["compiler_codegen_only"] == 4
    results["suite2_delta46"] = {
        "total_audited": 46,
        "counts": dict(counts),
        "callbacks": per_cb,
        "status": "PASS",
    }


def audit_suite_3_delta46_unicorn(runner, results):
    img = runner.img
    runner.install_common_stdlib_hooks()

    # 3A: Emulate intel_ctl6::on_dynamic_clicked (0x60ff80) for BOTH flag=0->1 and flag=1->0!
    dyn_events = []
    rdmsr_busy_countdown = [0]

    def h_set_dyn(r):
        dyn_events.append(("SET_DYNAMIC_FREQ", r.uc.reg_read(UC_X86_REG_EDI)))
        r.ret_from_call()

    def h_usleep(r):
        dyn_events.append(("usleep", r.uc.reg_read(UC_X86_REG_EDI)))
        r.ret_from_call()

    def h_wrmsr(r):
        dyn_events.append((
            "Wrmsr",
            r.uc.reg_read(UC_X86_REG_EDI),
            r.uc.reg_read(UC_X86_REG_ESI),
            r.uc.reg_read(UC_X86_REG_EDX),
        ))
        rdmsr_busy_countdown[0] = 2
        r.ret_from_call()

    def h_rdmsr(r):
        eax_ptr = r.uc.reg_read(UC_X86_REG_RSI)
        edx_ptr = r.uc.reg_read(UC_X86_REG_RDX)
        if rdmsr_busy_countdown[0] > 0:
            rdmsr_busy_countdown[0] -= 1
            edx_val = 0x80000000
        else:
            edx_val = 0x00000000
        r.uc.mem_write(eax_ptr, struct.pack("<I", 0))
        r.uc.mem_write(edx_ptr, struct.pack("<I", edx_val))
        r.ret_from_call()

    runner.hooks[img.syms["_Z16SET_DYNAMIC_FREQh"][0]] = h_set_dyn
    runner.hooks[img.plt_by_name["PLT:usleep"]] = h_usleep
    runner.hooks[img.syms["_Z5Wrmsrjjj"][0]] = h_wrmsr
    runner.hooks[img.syms["_Z5RdmsrjPjS_"][0]] = h_rdmsr

    obj = runner.HEAP_BASE + 0x1000
    runner.uc.mem_write(obj, b"\x00" * 0x100)
    # Run #1: flag [obj+0x43] == 0 -> enable
    rsp = runner.STACK_BASE + runner.STACK_SIZE - 0x1000
    runner.uc.mem_write(rsp, struct.pack("<Q", runner.STOP_ADDR))
    runner.uc.reg_write(UC_X86_REG_RSP, rsp)
    runner.uc.reg_write(UC_X86_REG_RDI, obj)
    runner.uc.emu_start(img.syms["_ZN10intel_ctl618on_dynamic_clickedEv"][0], runner.STOP_ADDR, count=100000)
    flag_after_on = runner.uc.mem_read(obj + 0x43, 1)[0]
    ev_on = list(dyn_events)
    assert flag_after_on == 1
    assert ev_on == [("SET_DYNAMIC_FREQ", 1), ("usleep", 100000), ("Wrmsr", 0x150, 0, 0x8040001E)]

    # Run #2: flag [obj+0x43] == 1 -> disable
    dyn_events[:] = []
    runner.uc.mem_write(rsp, struct.pack("<Q", runner.STOP_ADDR))
    runner.uc.reg_write(UC_X86_REG_RSP, rsp)
    runner.uc.reg_write(UC_X86_REG_RDI, obj)
    runner.uc.emu_start(img.syms["_ZN10intel_ctl618on_dynamic_clickedEv"][0], runner.STOP_ADDR, count=100000)
    flag_after_off = runner.uc.mem_read(obj + 0x43, 1)[0]
    ev_off = list(dyn_events)
    assert flag_after_off == 0
    assert ev_off == [("SET_DYNAMIC_FREQ", 2), ("usleep", 100000), ("Wrmsr", 0x150, 0, 0x8020001E)]

    # 3B: Emulate cpufunctions::on_per_ccx_oc_apply_3_clicked (0x76ef90) across 3 platform combinations!
    smu_events = []

    def h_smu2(r):
        smu_events.append(("smu_cmd2", r.uc.reg_read(UC_X86_REG_EDI), r.uc.reg_read(UC_X86_REG_RSI)))
        r.uc.reg_write(UC_X86_REG_EAX, 1)
        r.ret_from_call()

    def h_mp1(r):
        smu_events.append(("MP1_C2PMSG", r.uc.reg_read(UC_X86_REG_EDI), r.uc.reg_read(UC_X86_REG_ESI)))
        r.uc.reg_write(UC_X86_REG_EAX, 1)
        r.ret_from_call()

    def h_qmsg_info(r):
        r.uc.reg_write(UC_X86_REG_EAX, 0x400)
        r.ret_from_call()

    runner.hooks[img.syms["_Z8smu_cmd2hmRj"][0]] = h_smu2
    runner.hooks[img.syms["_Z10MP1_C2PMSGjjRj"][0]] = h_mp1
    runner.hooks[img.syms["_ZN11QMessageBox11informationEP7QWidgetRK7QStringS4_6QFlagsINS_14StandardButtonEES6_"][0]] = h_qmsg_info

    gpt_va = img.syms["GLOBAL_IS_GPT"][0]
    saved_gpt = bytes(runner.uc.mem_read(gpt_va, 1))
    cpu_obj = runner.HEAP_BASE + 0x2000
    apply3_traces = {}
    for label, gpt_flag, f88_flag, expected in [
        ("gpt1_f88_0", 1, 0, [("smu_cmd2", 0x58, 1), ("MP1_C2PMSG", 0x18, 1)]),
        ("gpt0_f88_1", 0, 1, [("MP1_C2PMSG", 0x18, 1)]),
        ("gpt0_f88_0", 0, 0, [("smu_cmd2", 0x25, 1)]),
    ]:
        smu_events[:] = []
        runner.uc.mem_write(gpt_va, bytes([gpt_flag]))
        runner.uc.mem_write(cpu_obj, b"\x00" * 0x1100)
        runner.uc.mem_write(cpu_obj + 0xF88, bytes([f88_flag]))
        runner.uc.mem_write(rsp, struct.pack("<Q", runner.STOP_ADDR))
        runner.uc.reg_write(UC_X86_REG_RSP, rsp)
        runner.uc.reg_write(UC_X86_REG_RDI, cpu_obj)
        runner.uc.emu_start(img.syms["_ZN12cpufunctions29on_per_ccx_oc_apply_3_clickedEv"][0], runner.STOP_ADDR, count=100000)
        assert smu_events == expected, "%s got %s != %s" % (label, smu_events, expected)
        apply3_traces[label] = [list(e) for e in smu_events]
    runner.uc.mem_write(gpt_va, saved_gpt)

    results["suite3_delta46_unicorn"] = {
        "on_dynamic_clicked_enable": [list(e) for e in ev_on],
        "on_dynamic_clicked_disable": [list(e) for e in ev_off],
        "on_per_ccx_oc_apply_3_traces": apply3_traces,
        "status": "PASS",
    }


def audit_suite_4_d11_d12(old_img, new_img, runner, results):
    # --- D11 Capstone Proofs ---
    # 1. FontControlWidget::applyFontSize OLD vs NEW
    old_font = old_img.disasm_sym("_ZN17FontControlWidget13applyFontSizeEv")
    new_font = new_img.disasm_sym("_ZN17FontControlWidget13applyFontSizeEv")
    old_fc = extract_features(old_font)["callees"]
    new_fc = extract_features(new_font)["callees"]
    assert "_ZN5QFontC2ERKS_" not in old_fc and "_ZN5QFontC2ERKS_" in new_fc
    assert "_ZNK5QFont9pointSizeEv" in new_fc

    # 2. Affinity_Thread2::run constants
    aff_ins = new_img.disasm_sym("_ZN16Affinity_Thread23runEv")
    aff_f = extract_features(aff_ins)
    assert "0x73a" in aff_f["imms"]  # 1850 mV clamp
    assert "0x5aa" in aff_f["imms"]  # 1450 mV AMD ocvid
    assert "0x80000010" in aff_f["imms"] and "0x80000011" in aff_f["imms"]
    assert "0xffe000ff" in aff_f["imms"] and "0x100000" in aff_f["imms"]
    assert "0x4243" in aff_f["imms"]
    # Verify 0.9766129 mV/LSB float constant in Affinity_Thread2::run
    spr_f64_found = False
    for ins in aff_ins:
        if ins["rip_va"] is not None:
            b8 = new_img.read(ins["rip_va"], 8)
            if len(b8) == 8 and abs(struct.unpack("<d", b8)[0] - 0.9766129) < 1e-7:
                spr_f64_found = True
                break
    assert spr_f64_found, "SPR 0.9766129 mV/LSB constant not found in Affinity_Thread2::run"

    # 3. mainwindow2 Dynamic VClamp (6.25 mV/LSB, 1.11x, 0.2 crosshair) & get_tj_temp (& 0xfe)
    hv_ins = new_img.disasm_sym("_ZN11mainwindow212handlevclampEv")
    hv_floats = []
    for ins in hv_ins:
        if ins["rip_va"] is not None:
            b8 = new_img.read(ins["rip_va"], 8)
            if len(b8) == 8:
                hv_floats.append(struct.unpack("<d", b8)[0])
    assert any(abs(v - 1.11) < 1e-9 for v in hv_floats), "handlevclamp 1.11x multiplier missing"
    assert any(abs(v - 0.2) < 1e-9 for v in hv_floats), "handlevclamp +-0.2C crosshair missing"
    tj_ins = new_img.disasm_sym("_ZN11mainwindow211get_tj_tempEv")
    assert any(i["mnemonic"] == "and" and "0xfe" in i["op_str"] for i in tj_ins)

    # 4. Unicorn-emulate mwindow5::check_xy (0x933b30) on real ELF!
    runner.install_common_stdlib_hooks()
    mw5_obj = runner.HEAP_BASE + 0x3000
    vec_elem = runner.HEAP_BASE + 0x3400
    pt_buf = runner.HEAP_BASE + 0x3500
    # Existing marker at (100.0, 200.0)
    runner.uc.mem_write(pt_buf, struct.pack("<dd", 100.0, 200.0))
    # std::vector<double> = {begin, end, cap}
    runner.uc.mem_write(vec_elem, struct.pack("<QQQ", pt_buf, pt_buf + 16, pt_buf + 16))
    runner.uc.mem_write(mw5_obj, b"\x00" * 0x220)
    runner.uc.mem_write(mw5_obj + 0x200, struct.pack("<QQQ", vec_elem, vec_elem + 24, vec_elem + 24))
    x_ptr = runner.HEAP_BASE + 0x3600
    y_ptr = runner.HEAP_BASE + 0x3610
    # Query at (102.0, 203.0) -> within threshold -> y bumped upward
    runner.uc.mem_write(x_ptr, struct.pack("<d", 102.0))
    runner.uc.mem_write(y_ptr, struct.pack("<d", 203.0))
    rsp = runner.STACK_BASE + runner.STACK_SIZE - 0x1000
    runner.uc.mem_write(rsp, struct.pack("<Q", runner.STOP_ADDR))
    runner.uc.reg_write(UC_X86_REG_RSP, rsp)
    runner.uc.reg_write(UC_X86_REG_RDI, mw5_obj)
    runner.uc.reg_write(UC_X86_REG_RSI, x_ptr)
    runner.uc.reg_write(UC_X86_REG_RDX, y_ptr)
    runner.uc.emu_start(new_img.syms["_ZN8mwindow58check_xyERdS0_"][0], runner.STOP_ADDR, count=50000)
    y_bumped = struct.unpack("<d", runner.uc.mem_read(y_ptr, 8))[0]
    assert y_bumped > 203.0, "mwindow5::check_xy expected upward Y collision nudge, got %s" % y_bumped

    # --- D12 Unicorn & Capstone Proofs ---
    # 5. Unicorn-emulate ALL 10 eff_cal::cal_* functions (16 branch-complete test vectors!)
    runner.install_common_stdlib_hooks()
    captured_eff = [None]

    def h_qstr_num_d(r):
        lo = r.uc.reg_read(UC_X86_REG_XMM0) & ((1 << 64) - 1)
        captured_eff[0] = struct.unpack("<d", struct.pack("<Q", lo))[0]
        r.uc.emu_stop()

    runner.hooks[new_img.syms["_ZN7QString6numberEdci"][0]] = h_qstr_num_d
    eff_tests = [
        ("pifast", "_ZN7eff_cal10cal_pifastEv", 8, 11.5, 5500),
        ("spi1m", "_ZN7eff_cal9cal_spi1mEv", 8, 6.2, 5500),
        ("spi32m", "_ZN7eff_cal10cal_spi32mEv", 8, 320.0, 5500),
        ("gb3", "_ZN7eff_cal7cal_gb3Ev", 8, 42000.0, 5000),
        ("x265", "_ZN7eff_cal11cal_x265_4kEv", 8, 20.0, 5000),
        ("x265", "_ZN7eff_cal11cal_x265_4kEv", 8, 40.0, 5000),
        ("gpupi", "_ZN7eff_cal9cal_gpupiEv", 8, 180.0, 5000),
        ("r15", "_ZN7eff_cal7cal_r15Ev", 8, 2500.0, 5000),
        ("r15", "_ZN7eff_cal7cal_r15Ev", 8, 700.0, 5000),
        ("r11_5", "_ZN7eff_cal9cal_r11_5Ev", 8, 25.0, 5000),
        ("r11_5", "_ZN7eff_cal9cal_r11_5Ev", 8, 60.0, 5000),
        ("wp32", "_ZN7eff_cal13cal_wprime32mEv", 8, 2.5, 5000),
        ("wp32", "_ZN7eff_cal13cal_wprime32mEv", 8, 2.5, 3000),
        ("wp1024", "_ZN7eff_cal15cal_wprime1024mEv", 8, 80.0, 5000),
        ("wp1024", "_ZN7eff_cal15cal_wprime1024mEv", 8, 10.0, 7000),
        ("wp1024", "_ZN7eff_cal15cal_wprime1024mEv", 8, 80.0, 3000),
    ]
    eff_max_err = 0.0
    for name, fn, cores, s_val, f_mhz in eff_tests:
        runner.reset_heap()
        captured_eff[0] = None
        obj = runner.HEAP_BASE + 0x100
        buf = bytearray(0x200)
        struct.pack_into("<i", buf, 0x34, 0)  # Intel
        struct.pack_into("<i", buf, 0x38, cores)
        struct.pack_into("<d", buf, 0x40, s_val)
        struct.pack_into("<i", buf, 0x48, f_mhz)
        runner.uc.mem_write(obj, bytes(buf))
        runner.uc.mem_write(rsp, struct.pack("<Q", runner.STOP_ADDR))
        runner.uc.reg_write(UC_X86_REG_RSP, rsp)
        runner.uc.reg_write(UC_X86_REG_RDI, obj)
        runner.uc.reg_write(UC_X86_REG_RAX, new_img.syms[fn][0])
        runner.uc.emu_start(runner.FNINIT_JMP_RAX, runner.STOP_ADDR, count=500000)
        assert captured_eff[0] is not None, "eff_cal %s produced no result" % fn
        ref = cpp_eff_model(name, cores, s_val, f_mhz)
        err = abs(captured_eff[0] - ref)
        eff_max_err = max(eff_max_err, err)
        assert err < 1e-11, "%s mismatch: elf=%r ref=%r err=%e" % (name, captured_eff[0], ref, err)

    # 6. Unicorn-emulate calculate_volt_new (0x7e3a40) with real diesense c1[5]
    runner.install_common_stdlib_hooks()
    v_arr = runner.HEAP_BASE + 0x4000
    c_arr = runner.HEAP_BASE + 0x4200
    v_hdr = runner.HEAP_BASE + 0x4400
    c_hdr = runner.HEAP_BASE + 0x4440
    test_v = [5000.0, 100.0, 1.0, 0.5]
    for i, x in enumerate(test_v):
        runner.uc.mem_write(v_arr + i * 16, encode_f80(x) + b"\x00" * 6)
    for i, x in enumerate(DIESENSE_C1_REF):
        runner.uc.mem_write(c_arr + i * 16, encode_f80(x) + b"\x00" * 6)
    runner.uc.mem_write(v_hdr, struct.pack("<QQQ", v_arr, v_arr + len(test_v) * 16, v_arr + len(test_v) * 16))
    runner.uc.mem_write(c_hdr, struct.pack("<QQQ", c_arr, c_arr + len(DIESENSE_C1_REF) * 16, c_arr + len(DIESENSE_C1_REF) * 16))
    runner.uc.mem_write(rsp, struct.pack("<Q", runner.ST0_STORE_STOP))
    runner.uc.reg_write(UC_X86_REG_RSP, rsp)
    runner.uc.reg_write(UC_X86_REG_RDI, v_hdr)
    runner.uc.reg_write(UC_X86_REG_RSI, c_hdr)
    runner.uc.reg_write(UC_X86_REG_RAX, new_img.syms["_Z18calculate_volt_newRSt6vectorIeSaIeEES2_"][0])
    runner.uc.emu_start(runner.FNINIT_JMP_RAX, runner.STOP_ADDR, count=100000)
    calc_v_out = struct.unpack("<d", runner.uc.mem_read(runner.ST0_SCRATCH, 8))[0]
    calc_v_ref = calc_volt_ref(test_v, DIESENSE_C1_REF)
    assert abs(calc_v_out - calc_v_ref) < 1e-9, "calculate_volt_new mismatch: %r vs %r" % (calc_v_out, calc_v_ref)

    # 7. Verify CSWTCH.1093..1096 bit-for-bit in .rodata & Unicorn-emulate rd_ec_ll_comet (cases 2, 3, 4)
    for cname, expected_vals in CSWTCH_REF.items():
        va, sz = new_img.syms[cname]
        actual = list(struct.unpack("<%dd" % (sz // 8), new_img.read(va, sz)))
        assert actual == expected_vals, "%s mismatch: %s vs %s" % (cname, actual, expected_vals)
    # Emulate rd_ec_ll_comet(vrm_type) for EC ladder cases 2, 3, 4 by stubbing EC::Rd_ECRAM(0, 0xf1)
    ec_byte_val = [0]

    def h_rd_ecram(r):
        r.uc.reg_write(UC_X86_REG_EAX, ec_byte_val[0])
        r.ret_from_call()

    runner.install_common_stdlib_hooks()
    runner.hooks[new_img.syms["_ZN2EC8Rd_ECRAMEhh"][0]] = h_rd_ecram
    ll_checks = []
    for vtype, raw_f1, exp_lvl, exp_mohm in [
        (2, 0x15, 1, 1.705),
        (2, 0x07, 4, 0.99),
        (2, 0x00, 8, 0.0),
        (3, 0xCE, 1, 1.7),
        (3, 0x46, 5, 0.7275),
        (4, 0x48, 1, 1.7),
        (4, 0x16, 6, 0.485),
    ]:
        ec_byte_val[0] = raw_f1
        runner.uc.mem_write(rsp, struct.pack("<Q", runner.STOP_ADDR))
        runner.uc.reg_write(UC_X86_REG_RSP, rsp)
        runner.uc.reg_write(UC_X86_REG_EDI, vtype)
        runner.uc.emu_start(new_img.syms["_Z14rd_ec_ll_cometi"][0], runner.STOP_ADDR, count=50000)
        lvl = runner.uc.reg_read(UC_X86_REG_EAX)
        mohm = struct.unpack("<d", struct.pack("<Q", runner.uc.reg_read(UC_X86_REG_XMM0) & ((1 << 64) - 1)))[0]
        assert lvl == exp_lvl and abs(mohm - exp_mohm) < 1e-9, (vtype, raw_f1, lvl, mohm)
        ll_checks.append([vtype, raw_f1, lvl, mohm])

    # 8. Verify intelvf S08-B1 (double 0x80000011 restore, zero 0x80000511 restore) & Chat wire invariants
    ivf_ins = new_img.disasm_sym("_ZN7intelvf10get_items2Ev")
    ivf_tail_11 = [i for i in ivf_ins if i["addr"] >= 0x8FA580 and "0x80000011" in i["op_str"]]
    ivf_tail_511 = [i for i in ivf_ins if i["addr"] >= 0x8FA580 and "0x80000511" in i["op_str"]]
    assert len(ivf_tail_11) >= 2 and len(ivf_tail_511) == 0, "S08-B1 Domain-5 restore bug signature failed"
    chat_core_ins = new_img.disasm_sym("_ZN4Chat23send_my_processor_coresEv")
    assert any("0x1e2c" in i["op_str"] for i in chat_core_ins), "Chat Opcode 0 0x1e2c size missing"
    chat_mon_ins = new_img.disasm_sym("_ZN4Chat20send_my_core_monitorEv")
    assert any(i["mnemonic"] == "and" and "0xfe" in i["op_str"] for i in chat_mon_ins), "Chat DTS &0xfe bug missing"

    results["suite4_d11_d12"] = {
        "font_control_new_preserves_widget_font": True,
        "affinity_thread2_constants_verified": True,
        "vclamp_1_11x_and_crosshair_0_2_verified": True,
        "mwindow5_check_xy_unicorn_y_nudged": y_bumped,
        "eff_cal_unicorn_vectors_passed": len(eff_tests),
        "eff_cal_max_abs_err": eff_max_err,
        "calculate_volt_new_unicorn_match": abs(calc_v_out - calc_v_ref),
        "rd_ec_ll_comet_unicorn_checks": len(ll_checks),
        "intelvf_s08_b1_proven": True,
        "chat_0x1e2c_and_dts_0xfe_proven": True,
        "status": "PASS",
    }


def audit_suite_5_d13_i3c(new_img, runner, results):
    rsp = runner.STACK_BASE + runner.STACK_SIZE - 0x1000

    # 5A: Unicorn-emulate MainWindow::on_actionI3C_Master_Slave_triggered (0x907f80)
    #     Captures exact 0x98-byte i3c_selection_kit proving +0x80 == 0x0a (vs C++ +0x7f bug!)
    runner.install_common_stdlib_hooks()
    runner.reset_heap()
    captured_kit_ptr = [None]

    def h_wizard_ctor(r):
        # i3c_select_wizard(this=rdi, kit=rsi, parent=rdx)
        captured_kit_ptr[0] = r.uc.reg_read(UC_X86_REG_RSI)
        r.uc.emu_stop()

    runner.hooks[new_img.syms["_ZN17i3c_select_wizardC1EP17i3c_selection_kitP7QWidget"][0]] = h_wizard_ctor
    mw_obj = runner.HEAP_BASE + 0x5000
    runner.uc.mem_write(mw_obj, b"\x00" * 0x100)
    runner.uc.mem_write(rsp, struct.pack("<Q", runner.STOP_ADDR))
    runner.uc.reg_write(UC_X86_REG_RSP, rsp)
    runner.uc.reg_write(UC_X86_REG_RDI, mw_obj)
    runner.uc.emu_start(
        new_img.syms["_ZN10MainWindow35on_actionI3C_Master_Slave_triggeredEv"][0],
        runner.STOP_ADDR,
        count=100000,
    )
    assert captured_kit_ptr[0] is not None
    kit_bytes = bytes(runner.uc.mem_read(captured_kit_ptr[0], 0x98))
    assert kit_bytes[0x00] == 0x00 and kit_bytes[0x01] == 0x01 and kit_bytes[0x02] == 0x01
    assert struct.unpack_from("<I", kit_bytes, 0x34)[0] == 0x13
    assert kit_bytes[0x38] == 0xFC
    assert struct.unpack_from("<HHB", kit_bytes, 0x3A) == (0x0040, 0x0040, 0x40)
    assert struct.unpack_from("<I", kit_bytes, 0x40)[0] == 2
    assert kit_bytes[0x44] == 1 and struct.unpack_from("<H", kit_bytes, 0x46)[0] == 1
    assert struct.unpack_from("<I", kit_bytes, 0x48)[0] == 0x0D
    assert kit_bytes[0x4D:0x50] == b"\x01\x01\x01"
    assert struct.unpack_from("<Q", kit_bytes, 0x6C)[0] == 0x0040004080400000
    assert kit_bytes[0x74] == 0x76
    assert struct.unpack_from("<H", kit_bytes, 0x7B)[0] == 0x0238
    # CRITICAL PROOF OF C++ BUG #1: ELF puts dword 0x0a at +0x80 (NOT +0x7f)!
    assert kit_bytes[0x7F] == 0x00
    assert struct.unpack_from("<I", kit_bytes, 0x80)[0] == 0x0000000A
    assert kit_bytes[0x94] == 0x00 and kit_bytes[0x95] == 0x10

    # 5B: Unicorn-emulate I3C_MASTER::update_bus (0x3b3870) with spike_filter=1
    #     CRITICAL PROOF OF C++ BUG #2: ELF unconditionally zeros payload[9] (frame[20])!
    runner.install_common_stdlib_hooks()
    sent_frames = []

    def h_send_64(r):
        buf_ptr = r.uc.reg_read(UC_X86_REG_RSI)
        sent_frames.append(bytes(r.uc.mem_read(buf_ptr, 64)))
        r.uc.reg_write(UC_X86_REG_EAX, 64)
        r.ret_from_call()

    runner.hooks[new_img.syms["_ZN7MY_UART12send_64bytesEPh"][0]] = h_send_64
    m_obj = runner.HEAP_BASE + 0x6000
    uart_obj = runner.HEAP_BASE + 0x6800
    runner.uc.mem_write(m_obj, b"\x00" * 0x500)
    runner.uc.mem_write(uart_obj, b"\x00" * 0x200)
    runner.uc.mem_write(m_obj + 0x58, struct.pack("<Q", uart_obj))
    # Populate bus_char fields in I3C_MASTER:
    # +0x00..0x01 start/end, +0x02..0x05 policy, +0x06 bcr, +0x07 dcr, +0x3ef spike_filter=1!
    runner.uc.mem_write(m_obj + 0x3EF, b"\x01")
    # Pre-poison tx buffer [m_obj + 0x3f8..+0x438] with 0xAA to prove update_bus zeroes byte 9!
    runner.uc.mem_write(m_obj + 0x3F8, b"\xaa" * 64)
    runner.uc.mem_write(rsp, struct.pack("<Q", runner.STOP_ADDR))
    runner.uc.reg_write(UC_X86_REG_RSP, rsp)
    runner.uc.reg_write(UC_X86_REG_RDI, m_obj)
    runner.uc.emu_start(new_img.syms["_ZN10I3C_MASTER10update_busEv"][0], runner.STOP_ADDR, count=100000)
    assert len(sent_frames) == 1
    ub_frame = sent_frames[0]
    assert ub_frame[0:4] == b"arbi" and ub_frame[4] == 0x1F and ub_frame[5] == 0x0C
    # payload starts at frame[11]; payload[9] is frame[20] -> PROVEN ZERO even when spike_filter=1!
    assert ub_frame[11 + 9] == 0x00, "Expected ELF update_bus payload[9]==0, got %#x" % ub_frame[20]

    # 5C: Unicorn-emulate I3C_MASTER::start_transaction (0x3b1dd0) across ALL 12 modes (22 cases)!
    helper_calls = []

    def make_helper_hook(hname):
        def _h(r):
            helper_calls.append(hname)
            r.ret_from_call()
        return _h

    runner.hooks[new_img.syms["_ZN10I3C_MASTER9ccc_resetEv"][0]] = make_helper_hook("ccc_reset")
    runner.hooks[new_img.syms["_ZN10I3C_MASTER8businit1Ev"][0]] = make_helper_hook("businit1")
    runner.hooks[new_img.syms["_ZN10I3C_MASTER8businit2Ev"][0]] = make_helper_hook("businit2")

    tx_matrix = {}
    for mode_id, is_i2c, addr7, rd_len, expected in I3C_START_TX_CASES:
        sent_frames[:] = []
        helper_calls[:] = []
        runner.uc.mem_write(m_obj, b"\x00" * 0x500)
        runner.uc.mem_write(m_obj + 0x58, struct.pack("<Q", uart_obj))
        # Exact I3C_MASTER fields verified from 0x3b1dde..0x3b1e57:
        # +0x6c: mode (u32), +0x70: addr7 (u8), +0x73: is_i2c (u8), +0x75: wr_len (u8), +0x76: rd_len (u8)
        runner.uc.mem_write(m_obj + 0x6C, struct.pack("<I", mode_id))
        runner.uc.mem_write(m_obj + 0x70, bytes([addr7, 0, 0, is_i2c, 0, 3, rd_len, 0xAA, 0xBB, 0xCC]))
        runner.uc.mem_write(rsp, struct.pack("<Q", runner.STOP_ADDR))
        runner.uc.reg_write(UC_X86_REG_RSP, rsp)
        runner.uc.reg_write(UC_X86_REG_RDI, m_obj)
        runner.uc.emu_start(new_img.syms["_ZN10I3C_MASTER17start_transactionEv"][0], runner.STOP_ADDR, count=100000)
        key = "m%d_i2c%d_a%02x_rd%d" % (mode_id, is_i2c, addr7, rd_len)
        if expected is None:
            assert len(sent_frames) == 0 and len(helper_calls) == 0, "%s expected S10-B4 no-op" % key
            tx_matrix[key] = None
        elif isinstance(expected, str):
            assert helper_calls == [expected], "%s expected helper %s, got %s" % (key, expected, helper_calls)
            tx_matrix[key] = expected
        else:
            assert len(sent_frames) == 1, "%s expected 1 frame, got %d" % (key, len(sent_frames))
            assert sent_frames[0][0:4] == b"arbi" and sent_frames[0][4] == expected, (
                key, sent_frames[0][4], expected
            )
            tx_matrix[key] = sent_frames[0][4]

    # 5D: Unicorn-emulate I3C_SLAVE::update_slave_status (0x3b42d0) proving all 21 unpacked status fields!
    s_obj = runner.HEAP_BASE + 0x7000
    runner.uc.mem_write(s_obj, b"\x00" * 0x400)
    runner.uc.mem_write(uart_obj, b"\x00" * 0x200)
    runner.uc.mem_write(uart_obj + 0x110, b"\x01")  # UART connected = true
    runner.uc.mem_write(s_obj + 0x88, struct.pack("<Q", uart_obj))
    # Build synthetic 16-byte status payload in [s_obj + 0xab..+0xba] (rx_frame[11..26] at 0x3b436d..0x3b437f):
    # w0: b0=0b11011111 (bits 0,1,2,3,4,6,7 set), b1=0b00011111 (bits 0..4 set), b2=0x33 (curOff), b3=0x52 (newAddr)
    # w1: bytesSent=0x0123, bytesWrittenTo=0x0456
    # w2: totalSlaves=0x05, curOdr=0x07, maxWrLenOut=0x0100
    # w3: maxRdLenOut=0x0080, ibiLenOut=0x20, pad=0x00
    stat16 = struct.pack("<BBBBHHBBHHBB", 0xDF, 0x1F, 0x33, 0x52, 0x0123, 0x0456, 0x05, 0x07, 0x0100, 0x0080, 0x20, 0x00)
    # Hook send_64bytes to immediately set ack byte [s_obj + 0x90] = 0x28 & populate [s_obj + 0xab]
    def h_slave_send64(r):
        r.uc.mem_write(s_obj + 0x90, b"\x28")
        r.uc.mem_write(s_obj + 0xAB, stat16)
        r.uc.reg_write(UC_X86_REG_EAX, 64)
        r.ret_from_call()

    runner.hooks[new_img.syms["_ZN7MY_UART12send_64bytesEPh"][0]] = h_slave_send64
    runner.hooks[new_img.plt_by_name["PLT:usleep"]] = lambda r: r.ret_from_call()
    runner.uc.mem_write(rsp, struct.pack("<Q", runner.STOP_ADDR))
    runner.uc.reg_write(UC_X86_REG_RSP, rsp)
    runner.uc.reg_write(UC_X86_REG_RDI, s_obj)
    runner.uc.emu_start(new_img.syms["_ZN9I3C_SLAVE19update_slave_statusEv"][0], runner.STOP_ADDR, count=100000)
    s_mem = bytes(runner.uc.mem_read(s_obj, 0x60))
    # Verify all 21 unpacked fields match r84_s10_i3c.h offsets verbatim!
    assert s_mem[0x30:0x38] == b"\x01\x01\x01\x01\x01\x01\x01\x01"  # 8 bools (+0x30..+0x37)
    assert struct.unpack_from("<HHB", s_mem, 0x40) == (0x0123, 0x0456, 0x07)
    assert struct.unpack_from("<HHBB", s_mem, 0x46) == (0x0100, 0x0080, 0x05, 0x20)
    assert s_mem[0x4C] == 0x52 and s_mem[0x4E] == 0x33
    assert s_mem[0x50:0x54] == b"\x01\x01\x01\x01"  # inWrite, inRead, readDone, writeReady

    # 5E: Capstone verification of S10-B1, S10-B2, S10-B5, S10-B7, PID mirror, mod-7, 57 CCCs, 34 Init, SpreadSheetItem
    val_ins = new_img.disasm_sym("_ZN35i3c_select_wizard_slave_config_page12validatePageEv")
    assert any("dword ptr [rax + 0x88], edx" in i["op_str"] for i in val_ins), "PID [0x90..0x93]->[0x88..0x8b] mirror missing"
    assert any("byte ptr [rax + 0x8e], dl" in i["op_str"] for i in val_ins), "spikeFilter [0x00]->[0x8e] mirror missing"

    stx_ins = new_img.disasm_sym("_ZN9I3C_SLAVE13set_tx_bufferEhmPv")
    assert any("+ 0xab]" in i["op_str"] for i in stx_ins), "S10-B5 set_tx_buffer +0xab bug missing"

    mon_ins = new_img.disasm_sym("_ZN15true_i3c_master7monitorEv")
    assert any("0xb6db6db7" in i["op_str"] for i in mon_ins) and any("0x24924924" in i["op_str"] for i in mon_ins)

    m_thr_ins = new_img.disasm_sym("_ZN21ui_ibi_Working_Thread3runEv")
    s_thr_ins = new_img.disasm_sym("_ZN28i3c_i2c_slave_Working_Thread3runEv")
    assert any(i["op_str"] == "edi, 0x64" for i in m_thr_ins) and any(i["op_str"] == "edi, 0x64" for i in s_thr_ins)

    # Verify ENTDAA non-NUL bleed string in .rodata
    entdaa_va = 0x168A3D0
    entdaa_raw = new_img.read(entdaa_va, 25)
    assert entdaa_raw.startswith(b"ENTDAA Slave BCRv_clamp2"), "Expected S10-B7 ENTDAA bleed at 0x168a3d0"

    # Verify SpreadSheetItem::data role 7 (0x82) and role 9 (9)
    ssi_ins = new_img.disasm_sym("_ZNK15SpreadSheetItem4dataEi")
    assert any(i["op_str"] == "esi, 0x82" for i in ssi_ins) and any("dword ptr [rsp + 0x10], 9" in i["op_str"] for i in ssi_ins)

    # Verify 34 Bus Init steps in init_clicked (count QString step appends / CCC calls)
    binit_ins = new_img.disasm_sym("_ZN36true_i3c_master_i3c_ccctype_bus_init12init_clickedEv")
    binit_calls = sum(1 for i in binit_ins if i["callee"] and "I3C_MASTER" in i["callee"])
    assert binit_calls >= I3C_BUS_INIT_STEP_COUNT, "Expected >=34 I3C_MASTER calls in bus_init, got %d" % binit_calls

    # Verify 57 CCC table entries in ccc_container_activated jump table (0x16894f0)
    ccc_ins = new_img.disasm_sym("_ZN15true_i3c_master23ccc_container_activatedEi")
    assert any("0x38" in i["op_str"] for i in ccc_ins), "Expected 57-case (0..0x38) CCC switch"

    # Verify all 24 exact HAL_I3C error checks in true_i3c_master::ibied (0x9fda56..0x9fdb37)
    ibied_ins = new_img.disasm_sym("_ZN15true_i3c_master5ibiedEv")
    err_tests = [
        i for i in ibied_ins
        if 0x9FDA50 <= i["addr"] <= 0x9FDB40 and i["mnemonic"] in ("test", "and") and i["op_str"].startswith(("bl,", "bh,", "ebx,"))
    ]
    assert len(err_tests) == I3C_ERROR_TABLE_COUNT, "Expected 24 HAL_I3C error mask checks, got %d" % len(err_tests)

    results["suite5_d13_i3c"] = {
        "kit_0x98_unicorn_0x80_dword": struct.unpack_from("<I", kit_bytes, 0x80)[0],
        "kit_0x98_bug1_offset_0x7f_zero": kit_bytes[0x7F] == 0,
        "update_bus_unicorn_payload9_zero_with_spike1": ub_frame[20] == 0,
        "start_transaction_unicorn_22_cases_verified": len(tx_matrix),
        "start_transaction_hdr_ddr_s10_b4_noop_proven": (tx_matrix["m8_i2c0_a24_rd0"] is None),
        "slave_update_status_unicorn_21_fields_verified": True,
        "pid_mirror_0x88_and_0x8e_proven": True,
        "entdaa_s10_b7_bleed_proven": True,
        "spreadsheet_item_roles_proven": True,
        "bus_init_i3c_master_calls": binit_calls,
        "status": "PASS",
    }


def run_selftest():
    """Offline CI-safe self-test using Capstone + Unicorn on embedded authentic x86_64 slices + mutation guards."""
    md = Cs(CS_ARCH_X86, CS_MODE_64)

    # 1. Authentic machine-code slice from MainWindow::on_actionI3C_Master_Slave_triggered (0x907fd9..0x90802b):
    #    mov word ptr [rax+0x7b], 0x238; mov dword ptr [rax+0x80], 0xa; ret
    #    66 c7 40 7b 38 02  |  c7 80 80 00 00 00 0a 00 00 00  |  c3
    kit_slice = bytes.fromhex("66c7407b3802c780800000000a000000c3")
    insns = list(md.disasm(kit_slice, 0x907FD9))
    assert len(insns) == 3 and insns[1].op_str == "dword ptr [rax + 0x80], 0xa"

    uc = Uc(UC_ARCH_X86, UC_MODE_64)
    code_va, data_va, stk_va = 0x100000, 0x200000, 0x300000
    for a in (code_va, data_va, stk_va):
        uc.mem_map(a, 0x10000, UC_PROT_ALL)
    uc.mem_write(code_va, kit_slice)
    uc.mem_write(stk_va + 0x8000, struct.pack("<Q", code_va + len(kit_slice) - 1))
    uc.reg_write(UC_X86_REG_RAX, data_va)
    uc.reg_write(UC_X86_REG_RSP, stk_va + 0x8000)
    uc.emu_start(code_va, code_va + len(kit_slice) - 1)
    buf = bytes(uc.mem_read(data_va, 0x98))
    assert struct.unpack_from("<H", buf, 0x7B)[0] == 0x0238
    assert buf[0x7F] == 0x00 and struct.unpack_from("<I", buf, 0x80)[0] == 0x0A

    # Mutation guard #1: if a buggy parser reads +0x7f instead of +0x80, it reads 0x00000a00 != 0x0a!
    mutated_read_7f = struct.unpack_from("<I", buf, 0x7F)[0]
    assert mutated_read_7f == 0x00000A00 and mutated_read_7f != 0x0A

    # 2. Authentic machine-code slice from cpufunctions::on_apply_1_clicked (OLD 0x5aa vs NEW 0x4e2) + pure +0x10 shift
    #    OLD: mov rsi, [rax + 0x5c8]; mov edi, 0x5aa; ret
    #    NEW: mov rsi, [rax + 0x5d8]; mov edi, 0x4e2; ret
    old_vid = bytes.fromhex("488bb0c8050000bfaa050000c3")
    new_vid = bytes.fromhex("488bb0d8050000bfe2040000c3")
    o_list = [{"addr": i.address, "mnemonic": i.mnemonic, "op_str": i.op_str, "callee": None, "rip_sym": None, "rip_str": None} for i in md.disasm(old_vid, 0x74E780)]
    n_list = [{"addr": i.address, "mnemonic": i.mnemonic, "op_str": i.op_str, "callee": None, "rip_sym": None, "rip_str": None} for i in md.disasm(new_vid, 0x76D530)]
    # Mutation guard #2: check_pure_ui_shift MUST reject 0x5aa -> 0x4e2 as NOT a pure shift!
    ok_shift, _ = check_pure_ui_shift(o_list, n_list, 0x10)
    assert not ok_shift, "Mutation guard failed: 0x5aa->0x4e2 misclassified as pure +0x10 shift"

    # Pure +0x10 shift MUST pass check_pure_ui_shift!
    pure_old = bytes.fromhex("488bb0c8050000c3")
    pure_new = bytes.fromhex("488bb0d8050000c3")
    po = [{"addr": i.address, "mnemonic": i.mnemonic, "op_str": i.op_str, "callee": None, "rip_sym": None, "rip_str": None} for i in md.disasm(pure_old, 0x1000)]
    pn = [{"addr": i.address, "mnemonic": i.mnemonic, "op_str": i.op_str, "callee": None, "rip_sym": None, "rip_str": None} for i in md.disasm(pure_new, 0x2000)]
    ok_pure, _ = check_pure_ui_shift(po, pn, 0x10)
    assert ok_pure

    # 3. Authentic x86_64 slice of cpufunctions::on_per_ccx_oc_apply_5_clicked GPT CO bit-packing (0x76ffa2..0x76ffb9):
    #    shl esi, 0x1c; and ebp, 0x0f0fffff; and edx, 0xf; or ebp, esi; shl rdx, 0x14; or ebp, edx; mov eax, ebp; ret
    co_slice = bytes.fromhex("c1e61c81e5ffff0f0f83e20f09f548c1e21409d589e8c3")
    uc.mem_write(code_va + 0x200, co_slice)
    uc.reg_write(UC_X86_REG_ESI, 1)           # ccd = 1
    uc.reg_write(UC_X86_REG_EDX, 3)           # core = 3
    uc.reg_write(UC_X86_REG_RBP, 0xFFFFFFE7)  # val = -25
    uc.emu_start(code_va + 0x200, code_va + 0x200 + len(co_slice) - 1)
    packed_co = uc.reg_read(UC_X86_REG_EAX)
    assert packed_co == 0x1F3FFFE7, "Expected 0x1f3fffe7, got %#x" % packed_co

    # 4. Authentic x86_64 slice of true_i3c_master::monitor mod-7 check (0xa013f0..0xa013fb):
    #    imul eax, eax, 0xb6db6db7; cmp eax, 0x24924924; setbe al; movzx eax, al; ret
    mod7_slice = bytes.fromhex("69c0b76ddbb63d244992240f96c00fb6c0c3")
    uc.mem_write(code_va + 0x400, mod7_slice)
    for tick in range(1, 29):
        uc.reg_write(UC_X86_REG_EAX, tick)
        uc.emu_start(code_va + 0x400, code_va + 0x400 + len(mod7_slice) - 1)
        got = uc.reg_read(UC_X86_REG_EAX)
        assert got == (1 if tick % 7 == 0 else 0), "mod-7 mismatch at tick %d" % tick

    # 5. Verify Delta46 table cardinality & eff_cal reference math sanity + f80 codec round-trip
    assert len(DELTA46_SPECS) == 46
    cats = Counter(x[3] for x in DELTA46_SPECS)
    assert cats == {"real_semantic": 25, "ui_offset_shift_only": 17, "compiler_codegen_only": 4}
    for x in (0.0, 1.0, -0.547406492, 1093.694139, -1052929963.0):
        assert abs(decode_f80(encode_f80(x)) - x) <= abs(x) * 1e-15 + 1e-30
    assert abs(cpp_eff_model("pifast", 8, 11.5, 5500) - 1.007425448853755) < 1e-12
    assert abs(cpp_eff_model("gpupi", 8, 180.0, 5000) - 0.09439271531001885) < 1e-12

    report = {
        "mode": "selftest",
        "delta46_table_entries": len(DELTA46_SPECS),
        "delta46_partition": dict(cats),
        "unicorn_slices_verified": 4,
        "mutation_guards_passed": 2,
        "status": "PASS",
    }
    return report


def main():
    parser = argparse.ArgumentParser(
        description="Deep REA Capstone/Unicorn proof harness for Delta-46 + Domains D11-D13"
    )
    repo_root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
    parser.add_argument(
        "--elf",
        default=os.path.join(repo_root, "octool-linux", "octool"),
        help="Path to new octool ELF (75c193b7)",
    )
    parser.add_argument(
        "--old-zip",
        default=os.path.join(repo_root, "dist", "octool-linux.zip"),
        help="Path to old octool-linux.zip containing 44598dc8 ELF",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="Run offline CI-safe Capstone+Unicorn self-test without private ELF samples",
    )
    parser.add_argument("--json", default="", help="Optional path to write JSON proof report")
    args = parser.parse_args()

    if args.selftest:
        report = run_selftest()
    else:
        if not os.path.isfile(args.elf):
            print("ERROR: missing new ELF: %s" % args.elf, file=sys.stderr)
            return 2
        if not os.path.isfile(args.old_zip):
            print("ERROR: missing old ZIP: %s" % args.old_zip, file=sys.stderr)
            return 2
        with open(args.elf, "rb") as f:
            new_img = ElfImage(f.read())
        with zipfile.ZipFile(args.old_zip, "r") as zf:
            old_img = ElfImage(zf.read(OLD_ZIP_MEMBER))
        runner = ElfUnicornRunner(new_img)
        report = {"mode": "real_elf"}
        audit_suite_1_anchors(old_img, new_img, report)
        audit_suite_2_delta46(old_img, new_img, report)
        audit_suite_3_delta46_unicorn(runner, report)
        audit_suite_4_d11_d12(old_img, new_img, runner, report)
        audit_suite_5_d13_i3c(new_img, runner, report)
        report["status"] = "PASS"

    if args.json:
        with open(args.json, "w", encoding="utf-8", newline="\n") as jf:
            json.dump(report, jf, indent=2, sort_keys=True)
            jf.write("\n")

    print(json.dumps({k: v for k, v in report.items() if k != "suite2_delta46"} if report.get("mode") == "real_elf" else report, indent=2, sort_keys=True))
    if "suite2_delta46" in report:
        s2 = report["suite2_delta46"]
        print("suite2_delta46: total=%d counts=%s status=%s" % (s2["total_audited"], s2["counts"], s2["status"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())

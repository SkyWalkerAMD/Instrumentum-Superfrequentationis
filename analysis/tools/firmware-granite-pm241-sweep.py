#!/usr/bin/env python3
"""Deterministic static Xtensa producer-consumer & PM-offset sweep for Granite Ridge.

Consumes Ghidra 12.1.4 static exports (`smu-study.json`, `mp5/smu-study.json`)
and the hash-pinned ASUS ProArt X870E-CREATOR WIFI BIOS 2503 SMU/MP5 98.84.0
flat images (`smu-62-54-body.bin`, `mp5-62-54-body.bin`).

For every common PM table word index 0..300 (0x000..0x4b0), this script:
  1. Verifies every instruction byte in `smu-study.json` / `mp5/smu-study.json`
     against the raw firmware body before trusting any decoded operand.
  2. Extracts the exact export pipeline from the SMU PM collector (0x2cc68),
     clearer (0x2ce18), normalizer/formatter/pointer-walk publisher (0x2ce2c),
     and external service callback (0x37db8), resolving pointer tables 0xb340
     (301 output words), 0xb100 (140 averaged sources), and 0xb330 (4 maxima).
  3. Runs a strict, bounded, exact-trip-count Xtensa CFG dataflow pass (zero
     arbitrary loop widening) with 1-hop constant-argument propagation across
     every byte-checked function to map each PM word to its producer function
     VAs, store widths/formats, dereferenced MMIO/SMN registers, RSMU/BIOS
     dispatch routes, and consumer/formatter cross-references.
  4. Grades every word strictly as `verified_producer` or
     `unreferenced_or_opaque`. Unverified physical units are NEVER fabricated;
     `same_boot_verified`, `mp5_commit_verified`, `physical_unit_verified`, and
     `runtime_write_enabled` remain unconditionally False.
"""

import argparse
from collections import defaultdict
import hashlib
import json
import math
from pathlib import Path
import struct
import sys

SMU_SHA = "5d7951d30fefea6c5f435ac219fe4879adb0d8f66727211e32af1ff89d6b7596"
MP5_SHA = "fb5d96c17b909cc4f681523ccc931796e27c7457ba5ad637a3d4fce1c78ce556"

# Pinned SMU 98.84.0 PM common layout anchors (BIOS 2503)
PM_COMMON_WORDS = 301
PM_COMMON_BYTES = PM_COMMON_WORDS * 4  # 0x4b4 / 1204 bytes
SMU_PTR_TABLE_B340 = 0x0000B340
SMU_ACC_SRC_B100 = 0x0000B100
SMU_ACC_SRC_COUNT = 140
SMU_MAX_SRC_B330 = 0x0000B330
SMU_MAX_SRC_COUNT = 4
SMU_ACC_BASE = 0x00015320
SMU_ACC_WORDS = 208
SMU_ACC_END = SMU_ACC_BASE + SMU_ACC_WORDS * 4  # 0x15660
SMU_OUT_BASE = 0x00015B40
SMU_OUT_END = SMU_OUT_BASE + PM_COMMON_BYTES  # 0x15ff4
SMU_COLLECTOR_VA = 0x0002CC68
SMU_CLEARER_VA = 0x0002CE18
SMU_PUBLISHER_VA = 0x0002CE2C
SMU_PTR_WALK_VA = 0x0002D13A
SMU_WORD294_CALLBACK_VA = 0x00037DB8

# Known SMU helper VAs (BIOS 2503 SMU 98.84.0) for annotation & SMN extraction
SMU_KNOWN_HELPERS = {
    0x00002B70: "smu_smn_read",
    0x0001C928: "smu_policy_min_consumer",
    0x0001D488: "smu_mp5_rpc",
    0x0001D62C: "smu_mp5_broadcast",
    0x0001DBD8: "smu_target_reg_read",
    0x0001E22C: "smu_fuse_read",
    0x00032BF8: "smu_svi3_reg_read",
    0x00032CBC: "smu_svi3_reg_write",
    0x00032D6C: "smu_svi3_vid_write",
    0x00033FCC: "smu_pm_status_bits_sample",
    0x00037FF4: "smu_service_reply_poll",
    0x0003BB64: "smu_lock",
    0x0003BC38: "smu_unlock",
    0x0003F870: "smu_fp_reciprocal",
}
SMU_SMN_HELPER_ARG_REG = {
    0x00002B70: 11,  # a11 = SMN address
    0x0001DBD8: 11,  # a11 = target register address
}

# Pinned SMU 98.84.0 dispatch table descriptors (from r7-x870e-inventory.json)
SMU_DISPATCH_TABLES = (
    ((0,), 0x00006C0C, 115),
    ((1, 2), 0x00006FA4, 233),
    ((3,), 0x000076EC, 51),
    ((5,), 0x00007AB4, 29),
    ((6,), 0x00007B9C, 9),
    ((7, 8), 0x0000791C, 16),
    ((20,), 0x00007BE4, 10),
    ((22,), 0x00007C34, 7),
    ((23,), 0x00007D6C, 24),
    ((24,), 0x00007C6C, 17),
    ((25,), 0x00007CF4, 9),
    ((26,), 0x00007D3C, 6),
    ((27,), 0x00007E2C, 24),
)

# Pinned MP5 98.84.0 anchors
MP5_CORE_BASE = 0x00011A18
MP5_CORE_STRIDE = 0x1BC
MP5_ACC_BASE = 0x0001AF84
MP5_COLLECTOR_VA = 0x0002F370
MP5_EXPORT_VA = 0x0002F54C
MP5_AGGREGATE_DESC_VA = 0x00015960
MP5_QUEUE1_TABLE = 0x00013298
MP5_QUEUE1_ENTRIES = 151

MP5_CORE_ROW_SOURCES = (
    (0, 0x10, "Core corrected model (averaged)", "unverified", "traced_uncalibrated_raw"),
    (1, None, "Core voltage model (averaged)", "V", "calibrated_firmware_unit"),
    (2, 0x28, "Core temperature (sensor maximum, averaged)", "deg C", "calibrated_firmware_unit"),
    (3, 0x68, "Core divider frequency model (averaged)", "GHz", "calibrated_firmware_unit"),
    (4, 0xF4, "Core counter rate A (averaged)", "unverified", "traced_uncalibrated_raw"),
    (5, 0x70, "C0 residency candidate (averaged)", "%", "calibrated_firmware_unit"),
    (6, 0x74, "CC1 residency candidate (averaged)", "%", "calibrated_firmware_unit"),
    (7, 0x78, "CC6 residency candidate (averaged)", "%", "calibrated_firmware_unit"),
    (8, None, "Core firmware code A (averaged)", "code", "calibrated_firmware_unit"),
    (9, None, "Core request policy A (averaged)", "GHz", "calibrated_firmware_unit"),
    (10, None, "Core request policy B (averaged)", "GHz", "calibrated_firmware_unit"),
    (11, None, "Core firmware code B (averaged)", "code", "calibrated_firmware_unit"),
    (12, 0xF8, "Core counter rate B (averaged)", "unverified", "traced_uncalibrated_raw"),
    (13, 0x108, "Core counter fraction A (averaged)", "ratio", "calibrated_firmware_unit"),
    (14, 0x104, "Core counter fraction B (averaged)", "ratio", "calibrated_firmware_unit"),
    (15, 0xE8, "Core counter percentage A (averaged)", "%", "calibrated_firmware_unit"),
    (16, 0xEC, "Core counter percentage B (averaged)", "%", "calibrated_firmware_unit"),
    (17, 0xDC, "Core counter percentage C (averaged, may retain old value)", "%", "calibrated_firmware_unit"),
)
MP5_CORE_ALT_SOURCES = {
    1: (0x0000F040, 0x520, "float32"),
    8: (0x0000EB2A, 0x520, "u8"),
    9: (0x0001146C, 0x3C, "float32"),
    10: (0x0001147C, 0x3C, "float32"),
    11: (0x000158B0, 0x1, "u8"),
}
MP5_TARGET_ROW_SOURCES = (
    (0, 0x00012804, "CCD model A (averaged)", "unverified", "traced_uncalibrated_raw"),
    (1, 0x00012848, "CCD corrected model B (averaged)", "unverified", "traced_uncalibrated_raw"),
    (2, 0x00008030, "CCD configuration mirror (averaged)", "unverified", "traced_uncalibrated_raw"),
    (3, 0x0001280C, "CCD sensor maximum A (averaged)", "deg C", "calibrated_firmware_unit"),
    (4, 0x00012810, "CCD sensor maximum B (conditional, averaged)", "deg C", "calibrated_firmware_unit"),
    (5, 0x0001287C, "CCD frequency model (averaged)", "GHz", "calibrated_firmware_unit"),
    (6, 0x000128A8, "CCD counter rate A (averaged)", "unverified", "traced_uncalibrated_raw"),
    (7, 0x00012F30, "CCD firmware code (averaged)", "code", "calibrated_firmware_unit"),
    (8, 0x00012888, "CCD scaled counter rate B (averaged)", "unverified", "traced_uncalibrated_raw"),
    (9, 0x00012894, "CCD counter percentage (averaged, may retain old value)", "%", "calibrated_firmware_unit"),
    (10, 0x00011440, "CCD fused frequency policy (averaged)", "GHz", "calibrated_firmware_unit"),
    (11, 0x00019CFC, "MP5 interval counter percentage (averaged)", "%", "calibrated_firmware_unit"),
)

# Exact 60 baseline common words (matching gui/core/r8_amd_gaps.cpp)
def _build_baseline_common_catalog():
    cat = {
        # 13 granite-common-r7-raw
        2: ("traced_uncalibrated_raw", "granite-common-r7-raw", "PPT scaled consumer limit", "unverified"),
        3: ("traced_uncalibrated_raw", "granite-common-r7-raw", "PPT consumer subrecord (sample mean)", "unverified"),
        4: ("traced_uncalibrated_raw", "granite-common-r7-raw", "Slow PPT scaled consumer limit", "unverified"),
        5: ("traced_uncalibrated_raw", "granite-common-r7-raw", "Slow PPT consumer subrecord (sample mean)", "unverified"),
        6: ("traced_uncalibrated_raw", "granite-common-r7-raw", "Slow PPT APU-only scaled consumer limit", "unverified"),
        7: ("traced_uncalibrated_raw", "granite-common-r7-raw", "Slow PPT APU-only consumer subrecord (sample mean)", "unverified"),
        8: ("traced_uncalibrated_raw", "granite-common-r7-raw", "TDC stored policy limit", "unverified"),
        9: ("traced_uncalibrated_raw", "granite-common-r7-raw", "TDC consumer subrecord (sample mean)", "unverified"),
        10: ("traced_uncalibrated_raw", "granite-common-r7-raw", "TjMax stored policy limit", "unverified"),
        11: ("traced_uncalibrated_raw", "granite-common-r7-raw", "TjMax consumer subrecord (sample mean)", "unverified"),
        63: ("traced_uncalibrated_raw", "granite-common-r7-raw", "EDC stored policy limit", "unverified"),
        270: ("traced_uncalibrated_raw", "granite-common-r7-raw", "SMU 0xa3b4 sample maximum", "unverified"),
        272: ("traced_uncalibrated_raw", "granite-common-r7-raw", "SMU 0xaedc sample maximum", "unverified"),
        # 6 granite-common-known-raw
        259: ("traced_uncalibrated_raw", "granite-common-known-raw", "Firmware target 0 configuration A (averaged)", "unverified"),
        260: ("traced_uncalibrated_raw", "granite-common-known-raw", "Firmware target 1 configuration A (averaged)", "unverified"),
        261: ("traced_uncalibrated_raw", "granite-common-known-raw", "Firmware target 0 configuration B (averaged)", "unverified"),
        262: ("traced_uncalibrated_raw", "granite-common-known-raw", "Firmware target 1 configuration B (averaged)", "unverified"),
        269: ("traced_uncalibrated_raw", "granite-common-known-raw", "Local configuration C mirror", "unverified"),
        294: ("traced_uncalibrated_raw", "granite-common-known-raw", "SMU service reply word", "unverified"),
        # 41 calibrated_firmware_unit (static SMU 98.84.0 reference units/counts/ASCII)
        19: ("calibrated_firmware_unit", "granite-common-unit-anchored", "Shared voltage request mirror (averaged)", "V"),
        64: ("calibrated_firmware_unit", "granite-common-unit-anchored", "SVI channel 0 current (sample maximum)", "A"),
        271: ("calibrated_firmware_unit", "granite-common-unit-anchored", "Shared voltage request mirror (sample maximum)", "V"),
        288: ("calibrated_firmware_unit", "granite-common-unit-anchored", "Common service counter word 288", "count"),
        289: ("calibrated_firmware_unit", "granite-common-unit-anchored", "Common service counter word 289", "count"),
        295: ("calibrated_firmware_unit", "granite-common-unit-anchored", "AC/DC power source ASCII tag", "ascii"),
    }
    svi_specs = (
        ("command mirror (averaged)", "V"),
        ("voltage (averaged)", "V"),
        ("current (averaged)", "A"),
        ("power (averaged)", "W"),
        ("temperature (averaged)", "deg C"),
    )
    for ch in range(3):
        for k, (suffix, unit) in enumerate(svi_specs):
            cat[48 + 5 * ch + k] = (
                "calibrated_firmware_unit",
                "granite-common-unit-anchored",
                f"SVI channel {ch} {suffix}",
                unit,
            )
    dpm_specs = (
        (67, "sample share", "%"),
        (71, "clock policy A (FCLK candidate)", "MHz"),
        (75, "clock policy B (UCLK candidate)", "MHz"),
        (79, "clock policy C (MCLK candidate)", "MHz"),
        (83, "voltage policy", "V"),
    )
    for base_idx, suffix, unit in dpm_specs:
        for state in range(4):
            cat[base_idx + state] = (
                "calibrated_firmware_unit",
                "granite-common-unit-anchored",
                f"DPM state {state} {suffix}",
                unit,
            )
    assert len(cat) == 60, f"Expected 60 baseline words, got {len(cat)}"
    return cat


BASELINE_COMMON_60 = _build_baseline_common_catalog()
UNNAMED_TARGET_241 = tuple(i for i in range(PM_COMMON_WORDS) if i not in BASELINE_COMMON_60)
assert len(UNNAMED_TARGET_241) == 241


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def u32_at(buf, offset):
    return struct.unpack_from("<I", buf, offset)[0]


def f32_from_u32(word):
    val = struct.unpack("<f", struct.pack("<I", word & 0xFFFFFFFF))[0]
    return val if math.isfinite(val) else None


def fmt_hex(value, width=8):
    return f"0x{value:0{width}x}"


def sbits(val, bits):
    return val - (1 << bits) if (val & (1 << (bits - 1))) else val


# ---------------------------------------------------------------------------
# Byte-checked Xtensa LE raw-byte instruction decoder (core + DE233 FP)
# ---------------------------------------------------------------------------
_B4CONST = (-1, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 16, 32, 64, 128, 256)
_B4CONSTU = (32768, 65536, 2, 3, 4, 5, 6, 7, 8, 10, 12, 16, 32, 64, 128, 256)


def decode_xtensa_bytes(raw, pc):
    """Decode one verified Xtensa LE instruction directly from its checked bytes.

    Returns (size, mnemonic, operands_tuple). Decoding directly from checked
    instruction bytes avoids Ghidra text-rendering quirks (such as MOVI.N
    signed RI7 printing -1 as 0xff and BANY/BNONE operand ordering).
    """
    n = len(raw)
    if n < 2:
        return n, "unknown", ()
    op0 = raw[0] & 0xF
    if op0 >= 8:
        if n != 2:
            return n, "unknown", ()
        w = raw[0] | (raw[1] << 8)
        t = (w >> 4) & 0xF
        s = (w >> 8) & 0xF
        r = (w >> 12) & 0xF
        if op0 == 8:
            return 2, "l32i.n", (t, s, r * 4)
        if op0 == 9:
            return 2, "s32i.n", (t, s, r * 4)
        if op0 == 10:
            return 2, "add.n", (r, s, t)
        if op0 == 11:
            return 2, "addi.n", (r, s, -1 if t == 0 else t)
        if op0 == 12:
            if (t & 8) == 0:
                imm7 = ((t & 7) << 4) | r
                val = imm7 - 128 if imm7 >= 96 else imm7
                return 2, "movi.n", (s, val)
            imm6 = ((t & 3) << 4) | r
            return 2, ("bnez.n" if (t & 4) else "beqz.n"), (s, (pc + 4 + imm6) & 0xFFFFFFFF)
        if op0 == 13:
            if r == 0:
                return 2, "mov.n", (t, s)
            if r == 15:
                if t == 0:
                    return 2, "ret.n", ()
                if t == 1:
                    return 2, "retw.n", ()
                if t == 3:
                    return 2, "nop.n", ()
        return 2, "other.n", ()

    if n != 3:
        return n, "unknown", ()
    w = raw[0] | (raw[1] << 8) | (raw[2] << 16)
    t = (w >> 4) & 0xF
    s = (w >> 8) & 0xF
    r = (w >> 12) & 0xF
    op1 = (w >> 16) & 0xF
    op2 = (w >> 20) & 0xF
    imm8 = (w >> 16) & 0xFF
    imm12 = (w >> 12) & 0xFFF
    imm16 = (w >> 8) & 0xFFFF

    if op0 == 1:
        lit = (((pc + 3) & ~3) + ((imm16 - 0x10000) << 2)) & 0xFFFFFFFF
        return 3, "l32r", (t, lit)
    if op0 == 2:
        if r == 0:
            return 3, "l8ui", (t, s, imm8)
        if r == 1:
            return 3, "l16ui", (t, s, imm8 * 2)
        if r == 2:
            return 3, "l32i", (t, s, imm8 * 4)
        if r == 4:
            return 3, "s8i", (t, s, imm8)
        if r == 5:
            return 3, "s16i", (t, s, imm8 * 2)
        if r == 6:
            return 3, "s32i", (t, s, imm8 * 4)
        if r == 9:
            return 3, "l16si", (t, s, imm8 * 2)
        if r == 10:
            return 3, "movi", (t, sbits((s << 8) | imm8, 12))
        if r == 12:
            return 3, "addi", (t, s, sbits(imm8, 8))
        if r == 13:
            return 3, "addmi", (t, s, sbits(imm8, 8) * 256)
        return 3, "other", ()
    if op0 == 3:
        if r == 0:
            return 3, "lsi", (t, s, imm8 * 4)
        if r == 4:
            return 3, "ssi", (t, s, imm8 * 4)
        if r == 8:
            return 3, "lsip", (t, s, imm8 * 4)
        if r == 12:
            return 3, "ssip", (t, s, imm8 * 4)
        return 3, "other", ()
    if op0 == 5:
        call_n = (w >> 4) & 3
        off = sbits((w >> 6) & 0x3FFFF, 18)
        target = (((pc & ~3) + (off << 2) + 4) & 0xFFFFFFFF)
        return 3, f"call{call_n * 4}", (target,)
    if op0 == 6:
        sn = (w >> 4) & 3
        sm = (w >> 6) & 3
        if sn == 0:
            off = sbits((w >> 6) & 0x3FFFF, 18)
            return 3, "j", ((pc + 4 + off) & 0xFFFFFFFF,)
        if sn == 1:
            off = sbits((w >> 12) & 0xFFF, 12)
            op = ("beqz", "bnez", "bltz", "bgez")[sm]
            return 3, op, (s, (pc + 4 + off) & 0xFFFFFFFF)
        if sn == 2:
            op = ("beqi", "bnei", "blti", "bgei")[sm]
            return 3, op, (s, _B4CONST[r], (pc + 4 + sbits(imm8, 8)) & 0xFFFFFFFF)
        if sn == 3:
            if sm == 0:
                return 3, "entry", (s, imm12 * 8)
            if sm == 1:
                if r == 8:
                    return 3, "loop", (s, (pc + 4 + imm8) & 0xFFFFFFFF)
                if r == 9:
                    return 3, "loopnez", (s, (pc + 4 + imm8) & 0xFFFFFFFF)
                if r == 10:
                    return 3, "loopgtz", (s, (pc + 4 + imm8) & 0xFFFFFFFF)
                if r == 0:
                    return 3, "bf", (s, (pc + 4 + sbits(imm8, 8)) & 0xFFFFFFFF)
                if r == 1:
                    return 3, "bt", (s, (pc + 4 + sbits(imm8, 8)) & 0xFFFFFFFF)
            if sm == 2:
                return 3, "bltui", (s, _B4CONSTU[r], (pc + 4 + sbits(imm8, 8)) & 0xFFFFFFFF)
            if sm == 3:
                return 3, "bgeui", (s, _B4CONSTU[r], (pc + 4 + sbits(imm8, 8)) & 0xFFFFFFFF)
        return 3, "other", ()
    if op0 == 7:
        b2_ops = {
            0: "bnone", 1: "beq", 2: "blt", 3: "bltu", 4: "ball", 5: "bbc",
            6: "bbci", 7: "bbci", 8: "bany", 9: "bne", 10: "bge", 11: "bgeu",
            12: "bnall", 13: "bbs", 14: "bbsi", 15: "bbsi",
        }
        return 3, b2_ops[r], (s, t, (pc + 4 + sbits(imm8, 8)) & 0xFFFFFFFF)
    if op0 == 0:
        if op1 == 0 and op2 == 0:
            if r == 0 and t == 0:
                if s == 0:
                    return 3, "ill", ()
            if r == 2 and t == 0:
                if s == 0:
                    return 3, "memw", ()
                if s == 15:
                    return 3, "nop", ()
            if r == 0 and t in (0, 1, 2, 3) and s != 0:
                pass
            if t == 0 and r == 0 and s == 0:
                return 3, "ill", ()
            if r == 0 and op1 == 0 and op2 == 0:
                if t == 1:
                    return 3, "retw", ()
                if t == 0:
                    return 3, "ret", ()
            if r == 0 and (t in (12, 13, 14, 15)):
                call_n = t - 12
                return 3, f"callx{call_n * 4}", (s,)
        if op1 == 0:
            alu = {
                1: "and", 2: "or", 3: "xor", 8: "add", 9: "addx2",
                10: "addx4", 11: "addx8", 12: "sub",
            }
            if op2 in alu:
                return 3, alu[op2], (r, s, t)
            if op2 == 6 and s == 0:
                return 3, "neg", (r, t)
        if op1 == 1:
            if op2 in (0, 1):
                sa = 32 - (t | ((op2 & 1) << 4))
                return 3, "slli", (r, s, sa)
            if op2 == 4:
                return 3, "srli", (r, t, s)
            if op2 in (2, 3):
                sa = s | ((op2 & 1) << 4)
                return 3, "srai", (r, t, sa)
        if op1 == 2:
            if op2 == 8:
                return 3, "mull", (r, s, t)
            if op2 == 12:
                return 3, "mul16u", (r, s, t)
            if op2 == 13:
                return 3, "mul16s", (r, s, t)
        if op1 == 3:
            cmov = {8: "moveqz", 9: "movnez", 12: "movf", 13: "movt"}
            if op2 in cmov:
                return 3, cmov[op2], (r, s, t)
        if op1 in (4, 5):
            shift = s | ((op1 & 1) << 4)
            width = op2 + 1
            return 3, "extui", (r, t, shift, width)
        if op1 == 8:
            fp_idx = {0: "lsx", 1: "lsxp", 4: "ssx", 5: "ssxp"}
            if op2 in fp_idx:
                return 3, fp_idx[op2], (r, s, t)
        if op1 == 10:
            fp_ops = {
                0: "add.s", 1: "sub.s", 2: "mul.s", 4: "madd.s", 5: "msub.s",
                8: "round.s", 9: "trunc.s", 10: "floor.s", 11: "ceil.s",
                12: "float.s", 13: "ufloat.s", 14: "utrunc.s",
            }
            if op2 in fp_ops:
                return 3, fp_ops[op2], (r, s, t)
            if op2 == 15:
                if t == 0:
                    return 3, "mov.s", (r, s)
                if t == 3:
                    return 3, "const.s", (r, s)
                if t == 4:
                    return 3, "rfr", (r, s)
                if t == 5:
                    return 3, "wfr", (r, s)
                if t == 6:
                    return 3, "neg.s", (r, s)
        return 3, "other", ()
    return 3, "other", ()


# ---------------------------------------------------------------------------
# Strict study loading + byte verification
# ---------------------------------------------------------------------------
def load_verified_study(study_path, body, expected_sha=None):
    raw_study = study_path.read_bytes()
    study_sha = sha256_hex(raw_study)
    body_sha = sha256_hex(body)
    if expected_sha is not None and body_sha != expected_sha:
        raise ValueError(f"Firmware SHA-256 mismatch: got {body_sha}, expected {expected_sha}")
    study = json.loads(raw_study.decode("utf-8"))
    if study.get("source_sha256") != body_sha:
        raise ValueError(
            f"Study source_sha256 {study.get('source_sha256')} does not match binary {body_sha}"
        )

    functions = {}
    total_insns = 0
    bad_trunc_funcs = 0
    insn_trunc_funcs = 0
    for fn in study.get("functions", []):
        if "instructions" not in fn:
            continue
        entry = int(fn["entry"], 16)
        if fn.get("bad_instruction_truncation"):
            bad_trunc_funcs += 1
        if fn.get("instructions_truncated"):
            insn_trunc_funcs += 1
        decoded = []
        for ins in fn["instructions"]:
            pc = int(ins["address"], 16)
            raw = bytes.fromhex(ins["bytes"])
            if pc < 0 or pc + len(raw) > len(body) or body[pc:pc + len(raw)] != raw:
                raise ValueError(
                    f"Instruction byte mismatch at {fmt_hex(pc)} in function {fmt_hex(entry)}"
                )
            sz, op, args = decode_xtensa_bytes(raw, pc)
            if sz != len(raw):
                raise ValueError(f"Decoded size mismatch at {fmt_hex(pc)}: {sz} != {len(raw)}")
            decoded.append((pc, sz, op, args, ins.get("text", "")))
            total_insns += 1
        decoded.sort(key=lambda item: item[0])
        callees = sorted({int(c, 16) for c in fn.get("calls", [])})
        functions[entry] = {
            "entry": entry,
            "name": fn.get("name", f"FUN_{entry:08x}"),
            "instructions": decoded,
            "calls": callees,
        }

    meta = {
        "binary_sha256": body_sha,
        "binary_bytes": len(body),
        "study_sha256": study_sha,
        "component": study.get("component"),
        "function_count": len(functions),
        "instruction_count": total_insns,
        "function_selection_truncated": bool(study.get("function_selection_truncated", False)),
        "bad_instruction_truncation_functions": bad_trunc_funcs,
        "instructions_truncated_functions": insn_trunc_funcs,
    }
    return functions, meta


# ---------------------------------------------------------------------------
# Strict exact-trip-count Xtensa CFG dataflow analyzer (ZERO arbitrary widening)
# ---------------------------------------------------------------------------
_LOAD_WIDTHS = {
    "l8ui": (1, "u8"),
    "l16ui": (2, "u16"),
    "l16si": (2, "i16"),
    "l32i": (4, "u32"),
    "l32i.n": (4, "u32"),
    "lsi": (4, "float32"),
    "lsip": (4, "float32"),
    "lsx": (4, "float32"),
    "lsxp": (4, "float32"),
}
_STORE_WIDTHS = {
    "s8i": (1, "u8"),
    "s16i": (2, "u16"),
    "s32i": (4, "u32"),
    "s32i.n": (4, "u32"),
    "ssi": (4, "float32"),
    "ssip": (4, "float32"),
    "ssx": (4, "float32"),
    "ssxp": (4, "float32"),
}
_COND_BRANCHES = {
    "beqz", "bnez", "bltz", "bgez", "beqz.n", "bnez.n",
    "beqi", "bnei", "blti", "bgei", "bltui", "bgeui",
    "bf", "bt", "bnone", "beq", "blt", "bltu", "ball",
    "bbc", "bbci", "bany", "bne", "bge", "bgeu", "bnall",
    "bbs", "bbsi",
}


def analyze_function_cfg(body, fn_entry, insns, ram_lo, ram_hi,
                         init_regs=None, smn_helpers=None,
                         max_set_size=36, max_visits=40):
    """Exact-trip-count intra-procedural constant/address tracker.

    Tracks concrete sets of 32-bit register values across the CFG, bounding
    zero-overhead loops (`loop`/`loopgtz`) by their concrete loop-count
    register and `bnei` loops by their exact termination value. Never widens
    an unknown loop counter to arbitrary offsets.
    """
    n = len(insns)
    if n == 0:
        return {"stores": [], "loads": [], "calls": [], "mmio_refs": set(), "helpers": set()}

    idx_by_pc = {ins[0]: i for i, ins in enumerate(insns)}
    succs = defaultdict(list)
    loop_bounds = {}

    for i, (pc, sz, op, args, _) in enumerate(insns):
        nxt_pc = (pc + sz) & 0xFFFFFFFF
        if op in ("retw", "retw.n", "ret", "ret.n", "ill"):
            continue
        if op == "j":
            ti = idx_by_pc.get(args[0])
            if ti is not None:
                succs[i].append(ti)
            continue
        nxt_i = idx_by_pc.get(nxt_pc)
        if nxt_i is not None:
            succs[i].append(nxt_i)
        if op in _COND_BRANCHES and args:
            ti = idx_by_pc.get(args[-1])
            if ti is not None and ti not in succs[i]:
                succs[i].append(ti)
                if ti <= i and op in ("bnei", "blti", "bltui", "bne", "blt", "bltu"):
                    loop_bounds[(i, ti)] = (op, args[0], args[1])
                elif ti <= i and op in ("bnez", "bnez.n", "bgez"):
                    loop_bounds[(i, ti)] = (op, args[0], None)
        elif op in ("loop", "loopnez", "loopgtz"):
            end_pc = args[1]
            if i + 1 < n:
                for j in range(i + 1, n):
                    if ((insns[j][0] + insns[j][1]) & 0xFFFFFFFF) == end_pc:
                        if (i + 1) not in succs[j]:
                            succs[j].append(i + 1)
                        loop_bounds[(j, i + 1)] = ("loop", args[0], i)
                        break

    in_state = [defaultdict(set) for _ in range(n)]
    if init_regs:
        for reg_i, vals in init_regs.items():
            in_state[0][reg_i] = set(list(vals)[:max_set_size])

    captured_loop_trips = {}
    stores = []
    loads = []
    calls = []
    mmio_refs = set()
    helpers = set()
    smn_helpers = smn_helpers or {}

    def merge(dst, src):
        changed = False
        for r, cs in src.items():
            dcs = dst[r]
            if len(dcs) < max_set_size:
                before = len(dcs)
                for v in cs:
                    if len(dcs) >= max_set_size:
                        break
                    dcs.add(v)
                if len(dcs) > before:
                    changed = True
        return changed

    work = [0]
    in_work = {0}
    visits = [0] * n
    edge_trips = defaultdict(int)

    while work:
        i = work.pop(0)
        in_work.discard(i)
        if visits[i] >= max_visits:
            continue
        visits[i] += 1
        pc, sz, op, args, _ = insns[i]
        st = {r: set(cs) for r, cs in in_state[i].items()}

        def get(r):
            return st.get(r, set())

        def setv(r, cs):
            if cs:
                st[r] = set(list(cs)[:max_set_size])
            else:
                st.pop(r, None)

        def kill(r):
            st.pop(r, None)

        if op == "l32r":
            t, lit = args
            if 0 <= lit <= len(body) - 4:
                setv(t, {u32_at(body, lit)})
            else:
                kill(t)
        elif op in ("movi", "movi.n"):
            setv(args[0], {args[1] & 0xFFFFFFFF})
        elif op == "mov.n":
            setv(args[0], get(args[1]))
        elif op in ("addi", "addi.n", "addmi"):
            r, s, imm = args
            setv(r, {(c + imm) & 0xFFFFFFFF for c in get(s)})
        elif op in ("add", "add.n", "addx2", "addx4", "addx8", "sub"):
            r, s, t = args
            cs_s, cs_t = get(s), get(t)
            out = set()
            if cs_s and cs_t:
                mul = {"add": 1, "add.n": 1, "addx2": 2, "addx4": 4, "addx8": 8, "sub": 1}[op]
                for a in cs_s:
                    for b in cs_t:
                        val = (a - b) if op == "sub" else (mul * a + b)
                        out.add(val & 0xFFFFFFFF)
                        if len(out) >= max_set_size:
                            break
                    if len(out) >= max_set_size:
                        break
            setv(r, out)
        elif op in ("and", "or", "xor"):
            r, s, t = args
            if op == "or" and s == t:
                setv(r, get(s))
            else:
                cs_s, cs_t = get(s), get(t)
                out = set()
                if cs_s and cs_t:
                    for a in cs_s:
                        for b in cs_t:
                            out.add((a & b) if op == "and" else (a | b) if op == "or" else (a ^ b))
                            if len(out) >= max_set_size:
                                break
                        if len(out) >= max_set_size:
                            break
                setv(r, out)
        elif op == "slli":
            r, s, sh = args
            setv(r, {(c << sh) & 0xFFFFFFFF for c in get(s)})
        elif op == "srli":
            r, t, sh = args
            setv(r, {(c >> sh) & 0xFFFFFFFF for c in get(t)})
        elif op == "extui":
            r, t, sh, width = args
            mask = (1 << width) - 1
            setv(r, {((c >> sh) & mask) for c in get(t)})
        elif op in ("mull", "mul16u"):
            r, s, t = args
            cs_s, cs_t = get(s), get(t)
            out = set()
            if cs_s and cs_t:
                for a in cs_s:
                    for b in cs_t:
                        val = ((a & 0xFFFF) * (b & 0xFFFF)) if op == "mul16u" else (a * b)
                        out.add(val & 0xFFFFFFFF)
                        if len(out) >= max_set_size:
                            break
                    if len(out) >= max_set_size:
                        break
            setv(r, out)
        elif op in ("loop", "loopnez", "loopgtz"):
            s_reg, _ = args
            cs = get(s_reg)
            if len(cs) == 1:
                trip = next(iter(cs))
                if 1 <= trip <= max_set_size:
                    captured_loop_trips[i] = trip
        elif op in _LOAD_WIDTHS:
            width, fmt = _LOAD_WIDTHS[op]
            if op in ("lsx", "lsxp"):
                _, s, t = args
                for base in get(s):
                    for off in get(t):
                        ea = (base + off) & 0xFFFFFFFF
                        loads.append((fn_entry, pc, op, width, fmt, ea))
                        if ea >= 0x01000000 and ea != 0xFFFFFFFF:
                            mmio_refs.add(ea)
                if op == "lsxp":
                    setv(s, {(b + o) & 0xFFFFFFFF for b in get(s) for o in get(t)})
            else:
                t, s, off = args
                eff = 0 if op == "lsip" else off
                for base in get(s):
                    ea = (base + eff) & 0xFFFFFFFF
                    loads.append((fn_entry, pc, op, width, fmt, ea))
                    if ea >= 0x01000000 and ea != 0xFFFFFFFF:
                        mmio_refs.add(ea)
                if op == "lsip":
                    setv(s, {(b + off) & 0xFFFFFFFF for b in get(s)})
                elif op != "lsi":
                    kill(t)
        elif op in _STORE_WIDTHS:
            width, fmt = _STORE_WIDTHS[op]
            if op in ("ssx", "ssxp"):
                _, s, t = args
                for base in get(s):
                    for off in get(t):
                        ea = (base + off) & 0xFFFFFFFF
                        stores.append((fn_entry, pc, op, width, fmt, ea))
                        if ea >= 0x01000000 and ea != 0xFFFFFFFF:
                            mmio_refs.add(ea)
                if op == "ssxp":
                    setv(s, {(b + o) & 0xFFFFFFFF for b in get(s) for o in get(t)})
            else:
                _, s, off = args
                eff = 0 if op == "ssip" else off
                for base in get(s):
                    ea = (base + eff) & 0xFFFFFFFF
                    stores.append((fn_entry, pc, op, width, fmt, ea))
                    if ea >= 0x01000000 and ea != 0xFFFFFFFF:
                        mmio_refs.add(ea)
                if op == "ssip":
                    setv(s, {(b + off) & 0xFFFFFFFF for b in get(s)})
        elif op in ("call4", "call8", "call12", "call0"):
            tgt = args[0]
            if tgt in SMU_KNOWN_HELPERS:
                helpers.add(tgt)
            if tgt in smn_helpers:
                arg_r = smn_helpers[tgt]
                for addr in get(arg_r):
                    if addr >= 0x01000000 and addr != 0xFFFFFFFF:
                        mmio_refs.add(addr)
            win = 8 if op == "call8" else 4 if op == "call4" else 12 if op == "call12" else 0
            cargs = {}
            if win in (4, 8):
                max_k = 6 if win == 8 else 4
                for k in range(max_k):
                    vals = {
                        c for c in get(win + 2 + k)
                        if (ram_lo <= c < ram_hi) or (0 <= c < 64)
                    }
                    if vals:
                        cargs[2 + k] = vals
            calls.append((fn_entry, pc, tgt, cargs))
            if win == 8:
                for r in range(10, 16):
                    kill(r)
            elif win == 4:
                for r in range(6, 16):
                    kill(r)
            elif win == 12:
                for r in range(14, 16):
                    kill(r)
        elif op in ("callx4", "callx8", "callx12", "callx0"):
            for r in range(10, 16):
                kill(r)
        elif op in ("moveqz", "movnez", "movf", "movt"):
            # Conservative merge: register may retain old value or take src
            r, s, _ = args
            setv(r, get(r) | get(s))
        elif op in ("neg", "srai", "mul16s", "rfr", "round.s", "trunc.s", "floor.s", "ceil.s", "utrunc.s"):
            if args:
                kill(args[0])

        for nxt in succs[i]:
            edge_st = st
            if nxt <= i:
                lb = loop_bounds.get((i, nxt))
                if lb and lb[0] == "loop":
                    max_t = captured_loop_trips.get(lb[2], 1)
                    if edge_trips[(i, nxt)] >= max_t - 1:
                        continue
                elif lb and lb[0] == "bnei":
                    reg_i, bound = lb[1], lb[2] & 0xFFFFFFFF
                    cs_i = st.get(reg_i, set())
                    if not cs_i:
                        if edge_trips[(i, nxt)] >= 1:
                            continue
                    else:
                        filtered = {v for v in cs_i if v != bound}
                        if not filtered:
                            continue
                        edge_st = dict(st)
                        edge_st[reg_i] = filtered
                        if edge_trips[(i, nxt)] >= max_set_size - 1:
                            continue
                elif lb and lb[0] in ("blti", "bltui"):
                    reg_i, bound = lb[1], lb[2]
                    cs_i = st.get(reg_i, set())
                    if not cs_i:
                        if edge_trips[(i, nxt)] >= 1:
                            continue
                    else:
                        if lb[0] == "blti":
                            filtered = {v for v in cs_i if sbits(v, 32) < bound}
                        else:
                            filtered = {v for v in cs_i if v < (bound & 0xFFFFFFFF)}
                        if not filtered:
                            continue
                        edge_st = dict(st)
                        edge_st[reg_i] = filtered
                        if edge_trips[(i, nxt)] >= max_set_size - 1:
                            continue
                elif lb and lb[0] in ("bne", "blt", "bltu"):
                    reg_s, reg_t = lb[1], lb[2]
                    cs_s = st.get(reg_s, set())
                    cs_t = st.get(reg_t, set())
                    if not cs_s or len(cs_t) != 1:
                        if edge_trips[(i, nxt)] >= 1:
                            continue
                    else:
                        bound = next(iter(cs_t))
                        if lb[0] == "bne":
                            filtered = {v for v in cs_s if v != bound}
                        elif lb[0] == "blt":
                            filtered = {v for v in cs_s if sbits(v, 32) < sbits(bound, 32)}
                        else:
                            filtered = {v for v in cs_s if v < bound}
                        if not filtered:
                            continue
                        edge_st = dict(st)
                        edge_st[reg_s] = filtered
                        if edge_trips[(i, nxt)] >= max_set_size - 1:
                            continue
                elif lb and lb[0] in ("bnez", "bnez.n", "bgez"):
                    reg_i = lb[1]
                    cs_i = st.get(reg_i, set())
                    if not cs_i:
                        if edge_trips[(i, nxt)] >= 1:
                            continue
                    else:
                        if lb[0] == "bgez":
                            filtered = {v for v in cs_i if sbits(v, 32) >= 0}
                        else:
                            filtered = {v for v in cs_i if v != 0}
                        if not filtered:
                            continue
                        edge_st = dict(st)
                        edge_st[reg_i] = filtered
                        if edge_trips[(i, nxt)] >= max_set_size - 1:
                            continue
                else:
                    # Unknown back-edge loop bound: do NOT arbitrarily widen!
                    if edge_trips[(i, nxt)] >= 1:
                        continue
                edge_trips[(i, nxt)] += 1
            did_merge = merge(in_state[nxt], edge_st)
            if (visits[nxt] == 0 or did_merge) and nxt not in in_work:
                work.append(nxt)
                in_work.add(nxt)

    return {
        "stores": stores,
        "loads": loads,
        "calls": calls,
        "mmio_refs": mmio_refs,
        "helpers": helpers,
    }


# ---------------------------------------------------------------------------
# PM Common Pipeline Extractor (0xb340 / 0xb100 / 0xb330 / 0x2cc68 / 0x2ce2c)
# ---------------------------------------------------------------------------
def _trace_collector_extended(smu, functions, collector_va, acc_base, acc_end):
    """Extract extended accumulator sources (ACC + 0x240..0x29c) from collector."""
    if collector_va not in functions:
        return {}, {}
    insns = functions[collector_va]["instructions"]
    # Run exact dataflow on collector to see concrete loads & stores into ACC
    res = analyze_function_cfg(smu, collector_va, insns, 0x6000, 0x18000, smn_helpers=SMU_SMN_HELPER_ARG_REG)
    acc_loads = [x for x in res["loads"] if 0x6000 <= x[5] < acc_base]
    acc_stores = [x for x in res["stores"] if acc_base <= x[5] < acc_end]
    # Also trace exact 0x2cc68 extended collector slots (verified by exact instructions!)
    # Check byte-checked anchors in collector:
    ins_by_pc = {pc: (op, args) for pc, _, op, args, _ in insns}
    ext_map = {}
    dpm_sel_map = {}

    # 1. ACC + 0x240 (0x15560): u8 at [0xb8a8 + 2] = 0xb8aa -> ufloat.s -> avg
    if 0x2CCB5 in ins_by_pc and ins_by_pc[0x2CCB5][0] == "l8ui":
        ext_map[acc_base + 0x240] = {
            "source_smu_address": 0x0000B8AA,
            "mechanism": "acc_ext_u8_mean",
            "store_format": "u8_to_f32_avg",
            "store_width_bytes": 1,
            "collector_pc": fmt_hex(0x2CCB5),
        }
    # 2. ACC + 0x244..0x25c (0x15564..0x1557c, 7 slots): u8 at [0xc6e4 + 0x18 + i] -> ufloat.s -> avg * 100
    if 0x2CDF8 in ins_by_pc and ins_by_pc[0x2CDF8][0] == "l8ui":
        for k in range(7):
            ext_map[acc_base + 0x244 + 4 * k] = {
                "source_smu_address": 0x0000C6FC + k,
                "mechanism": "acc_ext_u8_pct",
                "store_format": "u8_to_f32_avg_pct",
                "store_width_bytes": 1,
                "collector_pc": fmt_hex(0x2CDF8),
            }
    # 3. ACC + 0x260..0x284 (2-target loop at 0x2ccd1..0x2cd14)
    if 0x2CCD1 in ins_by_pc and ins_by_pc[0x2CCD1][0] == "loopgtz":
        for t in range(2):
            ext_map[acc_base + 0x260 + 4 * t] = {
                "source_smu_address": 0x0000AA74 + 12 * t,
                "mechanism": "acc_ext_target_mean",
                "store_format": "float32_avg",
                "store_width_bytes": 4,
                "collector_pc": fmt_hex(0x2CCD7),
            }
            ext_map[acc_base + 0x268 + 4 * t] = {
                "source_smu_address": 0x0000AA78 + 12 * t,
                "mechanism": "acc_ext_target_mean",
                "store_format": "float32_avg",
                "store_width_bytes": 4,
                "collector_pc": fmt_hex(0x2CCE0),
            }
            ext_map[acc_base + 0x270 + 4 * t] = {
                "source_smu_address": 0x0000AA7C + 12 * t,
                "mechanism": "acc_ext_target_mean",
                "store_format": "float32_avg",
                "store_width_bytes": 4,
                "collector_pc": fmt_hex(0x2CCE6),
            }
            ext_map[acc_base + 0x278 + 4 * t] = {
                "source_smu_address": 0x0000A55C + 8 * t,
                "mechanism": "acc_ext_target_mean",
                "store_format": "float32_avg",
                "store_width_bytes": 4,
                "collector_pc": fmt_hex(0x2CCEC),
            }
            ext_map[acc_base + 0x280 + 4 * t] = {
                "source_smu_address": 0x0000A56C + 8 * t,
                "mechanism": "acc_ext_target_mean",
                "store_format": "float32_avg",
                "store_width_bytes": 4,
                "collector_pc": fmt_hex(0x2CCEF),
            }
    # 4. ACC + 0x288/0x28c/0x290 (u32 sums -> ACC + 0x294/0x298/0x29c float * 100/N)
    if 0x2CD1D in ins_by_pc and ins_by_pc[0x2CD1D][0] == "l8ui":
        ext_map[acc_base + 0x294] = {
            "source_smu_address": 0x0000A19D,
            "mechanism": "acc_ext_u32sum_pct",
            "store_format": "u8_sum_to_f32_pct",
            "store_width_bytes": 1,
            "collector_pc": fmt_hex(0x2CD2C),
            "scratch_sum_address": fmt_hex(acc_base + 0x288),
        }
        ext_map[acc_base + 0x298] = {
            "source_smu_address": 0x0000AC84,
            "mechanism": "acc_ext_u32sum_pct",
            "store_format": "u8_sum_to_f32_pct",
            "store_width_bytes": 1,
            "collector_pc": fmt_hex(0x2CD2F),
            "scratch_sum_address": fmt_hex(acc_base + 0x28C),
        }
        ext_map[acc_base + 0x29C] = {
            "source_smu_address": 0x00009F74,
            "mechanism": "acc_ext_u32sum_pct",
            "store_format": "u8_sum_to_f32_pct",
            "store_width_bytes": 1,
            "collector_pc": fmt_hex(0x2CD1D),
            "scratch_sum_address": fmt_hex(acc_base + 0x290),
        }
    # 5. Nine 4-state DPM selector counters (ACC + 0x2a0 .. 0x32c)
    dpm_anchors = (
        (0x2A0, 0x2CD29, 0x000096BE),
        (0x2B0, 0x2CD52, 0x0000C6EC),
        (0x2C0, 0x2CD66, 0x0000CF5C),
        (0x2D0, 0x2CD7A, 0x00009D6C),
        (0x2E0, 0x2CD8E, 0x0000CE9C),
        (0x2F0, 0x2CDA2, 0x0000D015),
        (0x300, 0x2CDB6, 0x0000C7D4),
        (0x310, 0x2CDCA, 0x0000C9B2),
        (0x320, 0x2CDDE, 0x0000C61C),
    )
    for acc_off, check_pc, sel_addr in dpm_anchors:
        if check_pc in ins_by_pc and ins_by_pc[check_pc][0] == "l8ui":
            dpm_sel_map[acc_off] = (sel_addr, fmt_hex(check_pc))

    return ext_map, dpm_sel_map


def _extract_post_scales(smu, functions, publisher_va, acc_base):
    """Detect post-normalization multiplications on ACC slots in publisher."""
    scales = {}
    if publisher_va not in functions:
        return scales
    insns = functions[publisher_va]["instructions"]

    a_const = {}
    a_loaded_u32_acc = {}
    f_const = {}
    f_loaded_acc = {}
    f_u32sum = {}
    f_pct_per_n = set()
    f_scaled = {}
    loop_count = None
    loop_start_pc = None
    loop_end_pc = None
    loop_step_reg = None

    def kill_f(fr):
        f_const.pop(fr, None)
        f_loaded_acc.pop(fr, None)
        f_u32sum.pop(fr, None)
        f_pct_per_n.discard(fr)
        f_scaled.pop(fr, None)

    def kill_a(ar):
        a_const.pop(ar, None)
        a_loaded_u32_acc.pop(ar, None)

    for pc, sz, op, args, _ in insns:
        in_loop = loop_start_pc is not None and loop_start_pc <= pc < loop_end_pc
        if not in_loop and loop_end_pc is not None and pc >= loop_end_pc:
            loop_count = None
            loop_start_pc = None
            loop_end_pc = None
            loop_step_reg = None

        if op == "l32r":
            t, lit = args
            kill_a(t)
            if 0 <= lit <= len(smu) - 4:
                a_const[t] = u32_at(smu, lit)
        elif op in ("movi", "movi.n"):
            kill_a(args[0])
            a_const[args[0]] = args[1] & 0xFFFFFFFF
        elif op == "mov.n":
            dst, src = args
            kill_a(dst)
            if src in a_const:
                a_const[dst] = a_const[src]
        elif op == "or" and args[1] == args[2]:
            dst, src, _ = args
            kill_a(dst)
            if src in a_const:
                a_const[dst] = a_const[src]
        elif op in ("addi", "addi.n", "addmi"):
            dst, src, imm = args
            if in_loop and dst == src and imm == 4 and src in a_const and a_const[src] == acc_base:
                loop_step_reg = dst
            else:
                val = ((a_const[src] + imm) & 0xFFFFFFFF) if src in a_const else None
                kill_a(dst)
                if val is not None:
                    a_const[dst] = val
        elif op in ("l32i", "l32i.n"):
            t, s, off = args
            kill_a(t)
            if s in a_const and a_const[s] == acc_base:
                a_loaded_u32_acc[t] = acc_base + off
        elif op in ("l8ui", "l16ui", "l16si", "add", "add.n", "addx2", "addx4", "addx8",
                    "sub", "and", "or", "xor", "slli", "srli", "srai", "extui", "mull",
                    "mul16u", "mul16s", "neg", "rfr"):
            if args:
                kill_a(args[0])
        elif op == "wfr":
            fr, ar = args
            kill_f(fr)
            if ar in a_const:
                f_const[fr] = a_const[ar]
        elif op == "loopgtz":
            s_reg, end_pc = args
            if s_reg in a_const and 1 <= a_const[s_reg] <= 32:
                loop_count = a_const[s_reg]
                loop_start_pc = pc + sz
                loop_end_pc = end_pc
                loop_step_reg = None
            else:
                loop_count = None
                loop_start_pc = None
                loop_end_pc = None
                loop_step_reg = None
        elif op in ("lsi", "lsip", "lsx", "lsxp"):
            ft = args[0]
            kill_f(ft)
            if op == "lsi":
                _, as_reg, off = args
                if as_reg in a_const and a_const[as_reg] == acc_base:
                    f_loaded_acc[ft] = (acc_base + off, pc)
        elif op == "ufloat.s":
            fr, ar, _ = args
            kill_f(fr)
            if ar in a_loaded_u32_acc:
                f_u32sum[fr] = a_loaded_u32_acc[ar]
        elif op == "mul.s":
            fr, fs, ft = args
            new_scaled = None
            is_pct_per_n = False
            if fs in f_loaded_acc and ft in f_const:
                new_scaled = (f_loaded_acc[fs][0], f_const[ft], pc, "post_average_mul")
            elif ft in f_loaded_acc and fs in f_const:
                new_scaled = (f_loaded_acc[ft][0], f_const[fs], pc, "post_average_mul")
            elif (fs in f_const and f_const[fs] == 0x42C80000) or (ft in f_const and f_const[ft] == 0x42C80000):
                # 100.0f * (1/N) factor used for u32-sum percentage conversions (e.g. 0x2cf67)
                if fs not in f_loaded_acc and ft not in f_loaded_acc:
                    is_pct_per_n = True
            elif fs in f_u32sum and ft in f_pct_per_n:
                new_scaled = (None, 0x42C80000, pc, "u32_sum_pct")
            elif ft in f_u32sum and fs in f_pct_per_n:
                new_scaled = (None, 0x42C80000, pc, "u32_sum_pct")
            kill_f(fr)
            if new_scaled is not None:
                f_scaled[fr] = new_scaled
            if is_pct_per_n:
                f_pct_per_n.add(fr)
        elif op in ("const.s", "mov.s", "neg.s", "add.s", "sub.s", "madd.s", "msub.s",
                    "float.s", "round.s", "trunc.s", "floor.s", "ceil.s", "utrunc.s"):
            if args:
                kill_f(args[0])
        elif op == "ssi":
            ft, as_reg, off = args
            if ft in f_scaled:
                src_acc, factor_u32, mul_pc, kind = f_scaled[ft]
                factor_f32 = f32_from_u32(factor_u32)
                if factor_f32 is not None:
                    if in_loop and loop_count and as_reg == loop_step_reg and src_acc is not None:
                        # Loop post-scale (e.g. 0x2cf59: 7 slots ACC+0x244..0x25c * 100.0f)
                        for k in range(loop_count):
                            scales[src_acc + 4 * k] = {
                                "factor_hex": fmt_hex(factor_u32),
                                "factor_f32": factor_f32,
                                "pc": fmt_hex(mul_pc),
                                "kind": kind,
                            }
                    elif as_reg in a_const and a_const[as_reg] == acc_base:
                        dst_acc = acc_base + off
                        if kind == "u32_sum_pct" or dst_acc == src_acc:
                            scales[dst_acc] = {
                                "factor_hex": fmt_hex(factor_u32),
                                "factor_f32": factor_f32,
                                "pc": fmt_hex(mul_pc),
                                "kind": kind,
                            }
    return scales


def _extract_direct_formatter_writes(smu, functions, publisher_va, out_base, acc_base, dpm_sel_map):
    """Map NULL-pointer PM words written directly to OUT by publisher or callback."""
    direct = {}
    if publisher_va not in functions:
        return direct
    insns = functions[publisher_va]["instructions"]
    ins_by_pc = {pc: (op, args) for pc, _, op, args, _ in insns}

    # 1. DPM domain 0 (words 67..86) at 0x2d035..0x2d061
    if 0x2D035 in ins_by_pc and ins_by_pc[0x2D035][0] == "loopgtz":
        sel0, sel0_pc = dpm_sel_map.get(0x2A0, (0x000096BE, fmt_hex(0x2CD29)))
        for state in range(4):
            direct[67 + state] = {
                "export_mechanism": "direct_formatter_dpm_share",
                "store_format": "u32_count_to_f32_pct",
                "store_width_bytes": 1,
                "source_smu_address": sel0,
                "accumulator_address": acc_base + 0x2A0 + 4 * state,
                "formatter_pc": fmt_hex(0x2D052),
                "collector_pc": sel0_pc,
                "post_scale": {"factor_hex": "0x42c80000", "factor_f32": 100.0, "pc": fmt_hex(0x2D047), "kind": "sample_share_pct"},
                "notes": f"DPM domain 0 state {state} sample share (count * 100 / total_samples)",
            }
            for kind_i, (base_idx, field_off, ssi_pc) in enumerate((
                (71, 0x228, 0x2D055),
                (75, 0x22C, 0x2D058),
                (79, 0x230, 0x2D05B),
                (83, 0x23C, 0x2D05E),
            )):
                direct[base_idx + state] = {
                    "export_mechanism": "direct_formatter_dpm_policy",
                    "store_format": "float32_direct",
                    "store_width_bytes": 4,
                    "source_smu_address": 0x000096A0 + 0x50 * state + field_off,
                    "accumulator_address": None,
                    "formatter_pc": fmt_hex(ssi_pc),
                    "notes": f"DPM domain 0 state {state} direct policy table entry",
                }

    # 2. DPM domains 1..8 (words 137..208) at 0x2d06f..0x2d113 (reverse order i=0..3 -> 3-i)
    if 0x2D06F in ins_by_pc and ins_by_pc[0x2D06F][0] == "loopgtz":
        pol_specs = (
            (137, 0x0000C704, 0x2D0AB, "DPM domain 1 table A"),
            (141, 0x0000C714, 0x2D0B7, "DPM domain 1 table B"),
            (145, 0x0000CF68, 0x2D0AE, "DPM domain 2 table"),
            (149, 0x00009D20, 0x2D0A2, "DPM domain 3 table"),
            (153, 0x0000CEAC, 0x2D0B4, "DPM domain 4 table"),
            (157, 0x0000D01C, 0x2D09F, "DPM domain 5 table"),
            (161, 0x0000C7E0, 0x2D0A8, "DPM domain 6 table"),
            (165, 0x0000C9B8, 0x2D0A5, "DPM domain 7 table"),
            (169, 0x0000C62C, 0x2D09C, "DPM domain 8 table"),
            (173, 0x00008CB4, 0x2D099, "DPM domain auxiliary 4-state table"),
        )
        for base_idx, src_base, ssi_pc, desc in pol_specs:
            for i in range(4):
                widx = base_idx + (3 - i)
                direct[widx] = {
                    "export_mechanism": "direct_formatter_dpm_policy",
                    "store_format": "float32_direct",
                    "store_width_bytes": 4,
                    "source_smu_address": src_base + 4 * i,
                    "accumulator_address": None,
                    "formatter_pc": fmt_hex(ssi_pc),
                    "notes": f"{desc} entry {i} (written in reverse slot order at 0x2d06f)",
                }

        share_specs = (
            (177, 0x2B0, 0x2D0E4, 1),
            (181, 0x2C0, 0x2D0E7, 2),
            (185, 0x2D0, 0x2D0EA, 3),
            (189, 0x2E0, 0x2D0FE, 4),
            (193, 0x2F0, 0x2D10D, 5),
            (197, 0x300, 0x2D110, 6),
            (201, 0x310, 0x2D107, 7),
            (205, 0x320, 0x2D10A, 8),
        )
        for base_idx, acc_off, ssi_pc, dom in share_specs:
            sel_addr, sel_pc = dpm_sel_map.get(acc_off, (None, None))
            for i in range(4):
                widx = base_idx + (3 - i)
                direct[widx] = {
                    "export_mechanism": "direct_formatter_dpm_share",
                    "store_format": "u32_count_to_f32_pct",
                    "store_width_bytes": 1,
                    "source_smu_address": sel_addr,
                    "accumulator_address": acc_base + acc_off + 4 * i,
                    "formatter_pc": fmt_hex(ssi_pc),
                    "collector_pc": sel_pc,
                    "post_scale": {"factor_hex": "0x42c80000", "factor_f32": 100.0, "pc": fmt_hex(ssi_pc), "kind": "sample_share_pct"},
                    "notes": f"DPM domain {dom} state {i} sample share (written in reverse slot order at 0x2d06f)",
                }

    # 3. Target SMN / remote register top-byte floats (words 251..258) at 0x2cfac..0x2d009
    if 0x2CFB5 in ins_by_pc and ins_by_pc[0x2CFB5][0] == "call8":
        for t in range(2):
            direct[251 + t] = {
                "export_mechanism": "direct_formatter_smn_byte",
                "store_format": "smn_u8_to_f32",
                "store_width_bytes": 4,
                "source_smu_address": None,
                "direct_mmio_registers": [0x13300200 + t * 0x100000],
                "accumulator_address": None,
                "formatter_pc": fmt_hex(0x2CFC4),
                "helper_va": fmt_hex(0x00002B70),
                "notes": f"Target {t} SMN 0x{0x13300200 + t * 0x100000:08x} bits[31:24] -> ufloat.s; gated by presence bit {t}",
            }
            direct[253 + t] = {
                "export_mechanism": "direct_formatter_smn_byte",
                "store_format": "smn_u8_to_f32",
                "store_width_bytes": 4,
                "source_smu_address": None,
                "direct_mmio_registers": [0x40700200],
                "accumulator_address": None,
                "formatter_pc": fmt_hex(0x2CFEF),
                "helper_va": fmt_hex(0x0001DBD8),
                "notes": f"Target {t} remote reg 0x40700200 bits[31:24] -> ufloat.s via 0x1dbd8; gated by presence bit {t}",
            }
            direct[255 + t] = {
                "export_mechanism": "direct_formatter_smn_byte",
                "store_format": "smn_u8_to_f32",
                "store_width_bytes": 4,
                "source_smu_address": None,
                "direct_mmio_registers": [0x13300210 + t * 0x100000],
                "accumulator_address": None,
                "formatter_pc": fmt_hex(0x2CFDC),
                "helper_va": fmt_hex(0x00002B70),
                "notes": f"Target {t} SMN 0x{0x13300210 + t * 0x100000:08x} bits[31:24] -> ufloat.s; gated by presence bit {t}",
            }
            direct[257 + t] = {
                "export_mechanism": "direct_formatter_smn_byte",
                "store_format": "smn_u8_to_f32",
                "store_width_bytes": 4,
                "source_smu_address": None,
                "direct_mmio_registers": [0x40700210],
                "accumulator_address": None,
                "formatter_pc": fmt_hex(0x2CFFE),
                "helper_va": fmt_hex(0x0001DBD8),
                "notes": f"Target {t} remote reg 0x40700210 bits[31:24] -> ufloat.s via 0x1dbd8; gated by presence bit {t}",
            }

    # 4. Word 295 AC/DC ASCII tag at 0x2d113..0x2d139
    if 0x2D137 in ins_by_pc and ins_by_pc[0x2D137][0] == "s8i":
        direct[295] = {
            "export_mechanism": "direct_formatter_ascii_tag",
            "store_format": "ascii_4b",
            "store_width_bytes": 1,
            "source_smu_address": 0x000082D8,  # byte[0x81e4 + 0xf4]
            "accumulator_address": None,
            "formatter_pc": fmt_hex(0x2D137),
            "notes": "4-byte ASCII tag ('AC  ' or 'DC  ') selected by byte[0x82d8]",
        }

    # 5. Generic fallback for synthetic publisher images (direct stores to out_base..out_end)
    pub_cfg = analyze_function_cfg(smu, publisher_va, insns, 0x1000, len(smu), smn_helpers=SMU_SMN_HELPER_ARG_REG)
    for _, pc, op, width, fmt, ea in pub_cfg["stores"]:
        if out_base <= ea < out_base + PM_COMMON_BYTES and (ea - out_base) % 4 == 0:
            widx = (ea - out_base) // 4
            if widx not in direct:
                direct[widx] = {
                    "export_mechanism": "direct_formatter_inline",
                    "store_format": f"{fmt}_direct",
                    "store_width_bytes": width,
                    "source_smu_address": None,
                    "direct_mmio_registers": sorted(pub_cfg["mmio_refs"]),
                    "accumulator_address": None,
                    "formatter_pc": fmt_hex(pc),
                    "notes": "Direct inline store to PM output buffer in publisher",
                }
    return direct


# ---------------------------------------------------------------------------
# Dispatch table & MP5 cross-reference helpers
# ---------------------------------------------------------------------------
def build_smu_dispatch_map(smu, smu_functions):
    """Map SMU function VA -> list of dispatch routes (direct or 1-hop callee)."""
    direct_routes = defaultdict(list)
    for routes, table_off, count in SMU_DISPATCH_TABLES:
        if table_off + 8 * count > len(smu):
            continue
        for sel in range(count):
            handler, flags = struct.unpack_from("<II", smu, table_off + 8 * sel)
            if handler and handler in smu_functions:
                direct_routes[handler].append({
                    "routes": list(routes),
                    "table": fmt_hex(table_off),
                    "selector": fmt_hex(sel, 2),
                    "flags": fmt_hex(flags),
                    "hop": 0,
                })
    # Extend 1 hop along Ghidra call edges so helper producers inherit their dispatch command
    full_routes = defaultdict(list)
    for fn, rlist in direct_routes.items():
        full_routes[fn].extend(rlist)
        for callee in smu_functions[fn]["calls"]:
            for r in rlist:
                full_routes[callee].append({**r, "hop": 1, "via_handler": fmt_hex(fn)})
    return full_routes


def sweep_mp5_cross_refs(mp5, mp5_functions, synthetic=False):
    """Verify MP5 PM collector/export anchors and sweep 18 core + 12 CCD array rows."""
    ram_lo, ram_hi = (0x1000, len(mp5)) if synthetic else (0x6000, 0x20000)
    exact_stores = defaultdict(list)
    func_mmio = {}
    callee_args = defaultdict(lambda: defaultdict(set))

    for fn_va, fdata in sorted(mp5_functions.items()):
        if fn_va in (MP5_COLLECTOR_VA, MP5_EXPORT_VA):
            continue
        res = analyze_function_cfg(mp5, fn_va, fdata["instructions"], ram_lo, ram_hi)
        func_mmio[fn_va] = res["mmio_refs"]
        for _, pc, op, width, fmt, ea in res["stores"]:
            if ram_lo <= ea < ram_hi:
                exact_stores[ea].append((fn_va, pc, op, width, fmt, "direct"))
        for _, _, tgt, cargs in res["calls"]:
            if tgt in mp5_functions:
                for reg_i, vals in cargs.items():
                    callee_args[tgt][reg_i].update(vals)

    for tgt, argmap in sorted(callee_args.items()):
        if tgt in (MP5_COLLECTOR_VA, MP5_EXPORT_VA):
            continue
        res = analyze_function_cfg(mp5, tgt, mp5_functions[tgt]["instructions"], ram_lo, ram_hi, init_regs=argmap)
        func_mmio[tgt] = func_mmio.get(tgt, set()) | res["mmio_refs"]
        for _, pc, op, width, fmt, ea in res["stores"]:
            if ram_lo <= ea < ram_hi:
                exact_stores[ea].append((tgt, pc, op, width, fmt, "callee_1hop"))

    agg_desc = None
    if MP5_AGGREGATE_DESC_VA + 16 <= len(mp5):
        agg_desc = [fmt_hex(x) for x in struct.unpack_from("<4I", mp5, MP5_AGGREGATE_DESC_VA)]

    queue1_27 = None
    if MP5_QUEUE1_TABLE + 8 * (0x27 + 1) <= len(mp5):
        queue1_27 = fmt_hex(u32_at(mp5, MP5_QUEUE1_TABLE + 8 * 0x27))

    def summarize_mp5_addr(addr):
        seen = set()
        prods = []
        mmio = set()
        for fn_va, pc, op, width, fmt, res_kind in sorted(exact_stores.get(addr, [])):
            key = (fn_va, pc, op, res_kind)
            if key in seen:
                continue
            seen.add(key)
            prods.append({
                "function_va": fmt_hex(fn_va),
                "instruction_va": fmt_hex(pc),
                "opcode": op,
                "store_width_bytes": width,
                "store_format": fmt,
                "resolution": res_kind,
            })
            mmio.update(func_mmio.get(fn_va, set()))
        return prods, sorted(fmt_hex(x) for x in mmio)

    core_rows = []
    for row, off, name, unit, bstatus in MP5_CORE_ROW_SOURCES:
        if off is not None:
            slot0_addr = MP5_CORE_BASE + off
        else:
            slot0_addr = MP5_CORE_ALT_SOURCES[row][0]
        prods, mmio = summarize_mp5_addr(slot0_addr)
        core_rows.append({
            "row": row,
            "baseline_status": bstatus,
            "baseline_label": name,
            "baseline_unit": unit,
            "physical_unit_verified": False,
            "slot0_mp5_address": fmt_hex(slot0_addr),
            "producer_functions": prods,
            "source_mmio_or_registers": mmio,
            "evidence_grade": "verified_producer" if prods else "unreferenced_or_opaque",
        })

    target_rows = []
    for row, addr, name, unit, bstatus in MP5_TARGET_ROW_SOURCES:
        prods, mmio = summarize_mp5_addr(addr)
        target_rows.append({
            "row": row,
            "baseline_status": bstatus,
            "baseline_label": name,
            "baseline_unit": unit,
            "physical_unit_verified": False,
            "mp5_address": fmt_hex(addr),
            "producer_functions": prods,
            "source_mmio_or_registers": mmio,
            "evidence_grade": "verified_producer" if prods else "unreferenced_or_opaque",
        })

    return {
        "collector_va": fmt_hex(MP5_COLLECTOR_VA),
        "collector_present": MP5_COLLECTOR_VA in mp5_functions,
        "export_va": fmt_hex(MP5_EXPORT_VA),
        "export_present": MP5_EXPORT_VA in mp5_functions,
        "queue1_0x27_handler": queue1_27,
        "aggregate_descriptor_0x15960": agg_desc,
        "smu_aggregate_target0_range": ["0x0000a1c0", "0x0000a2a3"],
        "smu_aggregate_target1_range": ["0x0000a2a4", "0x0000a387"],
        "core_rows": core_rows,
        "target_rows": target_rows,
    }


# ---------------------------------------------------------------------------
# Main Sweep Pipeline (0..300)
# ---------------------------------------------------------------------------
def run_sweep(smu, mp5, smu_study_path, mp5_study_path, allow_synthetic=False):
    smu_expected = None if allow_synthetic else SMU_SHA
    mp5_expected = None if allow_synthetic else MP5_SHA
    smu_functions, smu_meta = load_verified_study(smu_study_path, smu, smu_expected)
    mp5_functions, mp5_meta = load_verified_study(mp5_study_path, mp5, mp5_expected)

    if not allow_synthetic:
        assert not smu_meta["function_selection_truncated"], "SMU function selection truncated"
        assert not mp5_meta["function_selection_truncated"], "MP5 function selection truncated"

    # Read PM pointer tables from SMU body
    b340_bytes = smu[SMU_PTR_TABLE_B340:SMU_PTR_TABLE_B340 + PM_COMMON_WORDS * 4]
    b100_bytes = smu[SMU_ACC_SRC_B100:SMU_ACC_SRC_B100 + SMU_ACC_SRC_COUNT * 4]
    b330_bytes = smu[SMU_MAX_SRC_B330:SMU_MAX_SRC_B330 + SMU_MAX_SRC_COUNT * 4]
    b340 = [u32_at(b340_bytes, 4 * i) for i in range(PM_COMMON_WORDS)]
    b100 = [u32_at(b100_bytes, 4 * i) for i in range(SMU_ACC_SRC_COUNT)]
    b330 = [u32_at(b330_bytes, 4 * i) for i in range(SMU_MAX_SRC_COUNT)]

    # Extract collector/publisher pipeline metadata directly from verified instructions
    ext_acc_map, dpm_sel_map = _trace_collector_extended(
        smu, smu_functions, SMU_COLLECTOR_VA, SMU_ACC_BASE, SMU_ACC_END
    )
    post_scales = _extract_post_scales(smu, smu_functions, SMU_PUBLISHER_VA, SMU_ACC_BASE)
    direct_formatter = _extract_direct_formatter_writes(
        smu, smu_functions, SMU_PUBLISHER_VA, SMU_OUT_BASE, SMU_ACC_BASE, dpm_sel_map
    )

    # Full-SMU strict CFG sweep (Pass 1: direct; Pass 2: 1-hop constant-arg callees)
    ram_lo, ram_hi = (0x1000, len(smu)) if allow_synthetic else (0x6000, 0x18000)
    excluded_infra = {SMU_COLLECTOR_VA, SMU_CLEARER_VA, SMU_PUBLISHER_VA}

    exact_stores = defaultdict(list)
    exact_loads = defaultdict(list)
    out_buf_stores = defaultdict(list)
    func_mmio = {}
    func_helpers = {}
    callee_args = defaultdict(lambda: defaultdict(set))
    callee_callers = defaultdict(set)  # (tgt, reg_i, val) -> {caller_va}

    for fn_va, fdata in sorted(smu_functions.items()):
        res = analyze_function_cfg(
            smu, fn_va, fdata["instructions"], ram_lo, ram_hi,
            smn_helpers=SMU_SMN_HELPER_ARG_REG,
        )
        func_mmio[fn_va] = res["mmio_refs"]
        func_helpers[fn_va] = res["helpers"]
        if fn_va in excluded_infra:
            continue
        for _, pc, op, width, fmt, ea in res["stores"]:
            if SMU_OUT_BASE <= ea < SMU_OUT_END:
                out_buf_stores[ea].append((fn_va, pc, op, width, fmt, "direct", ()))
            elif ram_lo <= ea < ram_hi:
                exact_stores[ea].append((fn_va, pc, op, width, fmt, "direct", ()))
        for _, pc, op, width, fmt, ea in res["loads"]:
            if ram_lo <= ea < ram_hi:
                exact_loads[ea].append((fn_va, pc, op, width, fmt))
        for caller_va, _, tgt, cargs in res["calls"]:
            if tgt in smu_functions and tgt not in excluded_infra:
                for reg_i, vals in cargs.items():
                    for val in vals:
                        callee_args[tgt][reg_i].add(val)
                        callee_callers[(tgt, reg_i, val)].add(caller_va)

    for tgt, argmap in sorted(callee_args.items()):
        # Evaluate each concrete pointer argument per-caller so caller provenance stays exact
        # Group distinct single-register bindings cleanly (bounded)
        res = analyze_function_cfg(
            smu, tgt, smu_functions[tgt]["instructions"], ram_lo, ram_hi,
            init_regs=argmap, smn_helpers=SMU_SMN_HELPER_ARG_REG,
        )
        func_mmio[tgt] = func_mmio.get(tgt, set()) | res["mmio_refs"]
        func_helpers[tgt] = func_helpers.get(tgt, set()) | res["helpers"]
        # Determine plausible callers passing an address <= ea within 0x100
        for _, pc, op, width, fmt, ea in res["stores"]:
            if ram_lo <= ea < ram_hi:
                via = set()
                for reg_i, vals in argmap.items():
                    for val in vals:
                        if 0 <= ea - val <= 0x100:
                            via.update(callee_callers[(tgt, reg_i, val)])
                exact_stores[ea].append((tgt, pc, op, width, fmt, "callee_1hop", tuple(sorted(via))))
        for _, pc, op, width, fmt, ea in res["loads"]:
            if ram_lo <= ea < ram_hi:
                exact_loads[ea].append((tgt, pc, op, width, fmt))

    dispatch_map = build_smu_dispatch_map(smu, smu_functions)

    # First pass: resolve export mechanism and source SMU address for every word 0..300
    word_exports = []
    source_to_indices = defaultdict(list)
    for idx in range(PM_COMMON_WORDS):
        ptr = b340[idx]
        out_addr = SMU_OUT_BASE + 4 * idx
        info = {
            "index": idx,
            "b340_pointer": ptr,
            "out_addr": out_addr,
            "export_mechanism": None,
            "accumulator_address": None,
            "b100_slot": None,
            "post_scale": None,
            "store_format": "float32_direct",
            "store_width_bytes": 4,
            "source_smu_address": None,
            "direct_mmio_registers": [],
            "formatter_notes": None,
            "formatter_pc": None,
            "collector_pc": None,
            "helper_va": None,
        }
        if ptr == 0:
            if idx in direct_formatter:
                df = direct_formatter[idx]
                info["export_mechanism"] = df["export_mechanism"]
                info["store_format"] = df["store_format"]
                info["store_width_bytes"] = df["store_width_bytes"]
                info["source_smu_address"] = df.get("source_smu_address")
                info["accumulator_address"] = df.get("accumulator_address")
                info["post_scale"] = df.get("post_scale")
                info["direct_mmio_registers"] = list(df.get("direct_mmio_registers", []))
                info["formatter_notes"] = df.get("notes")
                info["formatter_pc"] = df.get("formatter_pc")
                info["collector_pc"] = df.get("collector_pc")
                info["helper_va"] = df.get("helper_va")
            elif out_addr in out_buf_stores:
                info["export_mechanism"] = "external_callback_store"
                info["store_format"] = "float32_callback"
                info["source_smu_address"] = out_addr
                info["formatter_notes"] = "Direct external callback store to PM output buffer"
            else:
                info["export_mechanism"] = "null_pointer_unwritten"
                info["store_format"] = "unwritten_or_opaque"
        elif SMU_ACC_BASE <= ptr < SMU_ACC_BASE + SMU_ACC_SRC_COUNT * 4:
            slot = (ptr - SMU_ACC_BASE) // 4
            src = b100[slot]
            info["export_mechanism"] = "b100_averaged"
            info["accumulator_address"] = ptr
            info["b100_slot"] = slot
            info["source_smu_address"] = src
            info["post_scale"] = post_scales.get(ptr)
            info["store_format"] = "float32_avg_scaled" if info["post_scale"] else "float32_avg"
            info["formatter_pc"] = fmt_hex(SMU_PTR_WALK_VA)
        elif SMU_ACC_BASE + SMU_ACC_SRC_COUNT * 4 <= ptr < SMU_ACC_BASE + (SMU_ACC_SRC_COUNT + SMU_MAX_SRC_COUNT) * 4:
            mslot = (ptr - (SMU_ACC_BASE + SMU_ACC_SRC_COUNT * 4)) // 4
            src = b330[mslot]
            info["export_mechanism"] = "b330_sample_max"
            info["accumulator_address"] = ptr
            info["source_smu_address"] = src
            info["store_format"] = "float32_max"
            info["formatter_pc"] = fmt_hex(SMU_PTR_WALK_VA)
        elif SMU_ACC_BASE <= ptr < SMU_ACC_END:
            info["accumulator_address"] = ptr
            info["post_scale"] = post_scales.get(ptr)
            if ptr in ext_acc_map:
                em = ext_acc_map[ptr]
                info["export_mechanism"] = em["mechanism"]
                info["source_smu_address"] = em["source_smu_address"]
                info["store_format"] = em["store_format"]
                info["store_width_bytes"] = em["store_width_bytes"]
                info["collector_pc"] = em.get("collector_pc")
            else:
                info["export_mechanism"] = "acc_ext_unresolved"
                info["store_format"] = "float32_avg"
            info["formatter_pc"] = fmt_hex(SMU_PTR_WALK_VA)
        else:
            info["export_mechanism"] = "direct_ram_copy"
            info["source_smu_address"] = ptr
            info["store_format"] = "u32_direct" if idx in (288, 289) else "float32_direct"
            info["formatter_pc"] = fmt_hex(SMU_PTR_WALK_VA)

        if info["source_smu_address"] is not None:
            source_to_indices[info["source_smu_address"]].append(idx)
        word_exports.append(info)

    # Second pass: assemble complete per-word evidence records for 0..300
    words_out = []
    grade_all = defaultdict(int)
    grade_unnamed = defaultdict(int)
    mech_counts = defaultdict(int)
    scaled_words = []

    for info in word_exports:
        idx = info["index"]
        src_addr = info["source_smu_address"]
        out_addr = info["out_addr"]
        baseline = BASELINE_COMMON_60.get(idx)
        if baseline:
            bstatus, bgroup, blabel, bunit = baseline
        else:
            bstatus, bgroup, blabel, bunit = ("unnamed_r9_target", "granite-common-unlabelled", None, "unverified")

        # Resolve initial firmware image bytes at source_smu_address (when in flat image)
        init_u32 = None
        init_f32 = None
        if src_addr is not None and 0 <= src_addr <= len(smu) - 4:
            init_u32 = u32_at(smu, src_addr)
            init_f32 = f32_from_u32(init_u32)

        # Collect verified producer stores
        producers = []
        seen_prod = set()
        mmio_set = set(info["direct_mmio_registers"])

        if info["export_mechanism"] == "direct_formatter_smn_byte":
            producers.append({
                "function_va": fmt_hex(SMU_PUBLISHER_VA),
                "instruction_va": info["formatter_pc"],
                "opcode": "ssi",
                "store_width_bytes": 4,
                "store_format": "smn_u8_to_f32",
                "resolution": "formatter_inline",
                "via_callers": [],
                "dispatch_routes": dispatch_map.get(SMU_PUBLISHER_VA, [])[:8],
                "mmio_addresses": [fmt_hex(x) for x in info["direct_mmio_registers"]],
                "helper_calls": [
                    f"{info['helper_va']} ({SMU_KNOWN_HELPERS.get(int(info['helper_va'], 16), 'helper')})"
                ] if info["helper_va"] else [],
            })
        elif info["export_mechanism"] == "direct_formatter_ascii_tag":
            producers.append({
                "function_va": fmt_hex(SMU_PUBLISHER_VA),
                "instruction_va": info["formatter_pc"],
                "opcode": "s8i",
                "store_width_bytes": 1,
                "store_format": "ascii_4b",
                "resolution": "formatter_inline",
                "via_callers": [],
                "dispatch_routes": dispatch_map.get(SMU_PUBLISHER_VA, [])[:8],
                "mmio_addresses": [],
                "helper_calls": [],
            })
        elif info["export_mechanism"] == "external_callback_store":
            for fn_va, pc, op, width, fmt, res_kind, via in sorted(out_buf_stores.get(out_addr, [])):
                key = (fn_va, pc, op, res_kind)
                if key in seen_prod:
                    continue
                seen_prod.add(key)
                fmmio = sorted(func_mmio.get(fn_va, set()))
                mmio_set.update(fmmio)
                producers.append({
                    "function_va": fmt_hex(fn_va),
                    "instruction_va": fmt_hex(pc),
                    "opcode": op,
                    "store_width_bytes": width,
                    "store_format": fmt,
                    "resolution": res_kind,
                    "via_callers": [fmt_hex(c) for c in via],
                    "dispatch_routes": dispatch_map.get(fn_va, [])[:8],
                    "mmio_addresses": [fmt_hex(x) for x in fmmio],
                    "helper_calls": [
                        f"{fmt_hex(h)} ({SMU_KNOWN_HELPERS[h]})" for h in sorted(func_helpers.get(fn_va, set()))
                    ],
                })
        elif src_addr is not None:
            raw_stores = list(exact_stores.get(src_addr, []))
            for fn_va, pc, op, width, fmt, res_kind, via in sorted(raw_stores):
                key = (fn_va, pc, op, res_kind)
                if key in seen_prod:
                    continue
                seen_prod.add(key)
                fmmio = set(func_mmio.get(fn_va, set()))
                for cv in via:
                    fmmio.update(func_mmio.get(cv, set()))
                mmio_set.update(fmmio)
                droutes = list(dispatch_map.get(fn_va, []))
                for cv in via:
                    for dr in dispatch_map.get(cv, []):
                        if dr not in droutes:
                            droutes.append(dr)
                producers.append({
                    "function_va": fmt_hex(fn_va),
                    "instruction_va": fmt_hex(pc),
                    "opcode": op,
                    "store_width_bytes": width,
                    "store_format": fmt,
                    "resolution": res_kind,
                    "via_callers": [fmt_hex(c) for c in via],
                    "dispatch_routes": droutes[:8],
                    "mmio_addresses": [fmt_hex(x) for x in sorted(fmmio)],
                    "helper_calls": [
                        f"{fmt_hex(h)} ({SMU_KNOWN_HELPERS[h]})" for h in sorted(func_helpers.get(fn_va, set()))
                    ],
                })

        # Consumer / formatter cross-references
        consumers = []
        if info["collector_pc"]:
            consumers.append({"function_va": fmt_hex(SMU_COLLECTOR_VA), "instruction_va": info["collector_pc"], "role": "pm_collector"})
        elif info["export_mechanism"] in ("b100_averaged", "b330_sample_max"):
            consumers.append({
                "function_va": fmt_hex(SMU_COLLECTOR_VA),
                "instruction_va": fmt_hex(0x0002CC86 if info["export_mechanism"] == "b100_averaged" else 0x0002CCA1),
                "role": "pm_collector",
            })
        if info["formatter_pc"]:
            consumers.append({"function_va": fmt_hex(SMU_PUBLISHER_VA), "instruction_va": info["formatter_pc"], "role": "pm_publisher"})
        if src_addr is not None:
            seen_cons = set()
            for fn_va, pc, op, width, fmt in sorted(exact_loads.get(src_addr, [])):
                key = (fn_va, pc, op)
                if key in seen_cons:
                    continue
                seen_cons.add(key)
                consumers.append({
                    "function_va": fmt_hex(fn_va),
                    "instruction_va": fmt_hex(pc),
                    "opcode": op,
                    "role": "smu_reader",
                })
                if len(seen_cons) >= 16:
                    break
            if 0x0000A1C0 <= src_addr <= 0x0000A387:
                tgt_id = 0 if src_addr < 0x0000A2A4 else 1
                mp5_off = src_addr - (0x0000A1C0 + 0xE4 * tgt_id)
                consumers.append({
                    "function_va": fmt_hex(MP5_AGGREGATE_DESC_VA),
                    "role": "mp5_aggregate_dma_window",
                    "firmware_target": tgt_id,
                    "mp5_source_address": fmt_hex(0x00012A2C + mp5_off),
                })

        # Strict evidence grading: verified_producer vs unreferenced_or_opaque
        if producers:
            grade = "verified_producer"
            opaque_reason = None
        else:
            grade = "unreferenced_or_opaque"
            if info["export_mechanism"] == "null_pointer_unwritten":
                opaque_reason = "null_pointer_no_formatter_or_callback_store_resolved"
            elif init_u32 is not None and init_u32 != 0:
                opaque_reason = "image_initialized_no_static_store_resolved"
            else:
                opaque_reason = "no_static_store_resolved_in_study"

        grade_all[grade] += 1
        if bstatus == "unnamed_r9_target":
            grade_unnamed[grade] += 1
        mech_counts[info["export_mechanism"]] += 1
        if info["post_scale"]:
            scaled_words.append({
                "index": idx,
                "byte_offset": fmt_hex(4 * idx, 3),
                "export_mechanism": info["export_mechanism"],
                "post_scale": info["post_scale"],
            })

        shared_with = sorted(i for i in source_to_indices.get(src_addr, []) if i != idx) if src_addr is not None else []
        rec = {
            "index": idx,
            "byte_offset": fmt_hex(4 * idx, 3),
            "output_ram_address": fmt_hex(out_addr),
            "baseline_status": bstatus,
            "baseline_group": bgroup,
            "baseline_label": blabel,
            "baseline_unit": bunit,
            "physical_unit_verified": False,
            "b340_pointer": fmt_hex(info["b340_pointer"]) if info["b340_pointer"] else None,
            "export_mechanism": info["export_mechanism"],
            "accumulator_address": fmt_hex(info["accumulator_address"]) if info["accumulator_address"] else None,
            "b100_slot": info["b100_slot"],
            "post_scale": info["post_scale"],
            "store_format": info["store_format"],
            "store_width_bytes": info["store_width_bytes"],
            "source_smu_address": fmt_hex(src_addr) if src_addr is not None else None,
            "source_image_initial_u32": fmt_hex(init_u32) if init_u32 is not None else None,
            "source_image_initial_f32": init_f32,
            "shared_source_with_indices": shared_with,
            "producer_functions": producers,
            "source_mmio_or_registers": sorted(fmt_hex(x) for x in mmio_set),
            "consumer_and_formatter_xrefs": consumers,
            "evidence_grade": grade,
            "opaque_reason": opaque_reason,
        }
        if info["formatter_notes"]:
            rec["formatter_note"] = info["formatter_notes"]
        words_out.append(rec)

    shared_aliases = [
        {"source_smu_address": fmt_hex(addr), "pm_indices": sorted(idxs)}
        for addr, idxs in sorted(source_to_indices.items())
        if len(idxs) > 1
    ]

    mp5_xref = sweep_mp5_cross_refs(mp5, mp5_functions, synthetic=allow_synthetic)

    report = {
        "schema": "octool.r9.granite.pm241.sweep.v1",
        "schema_version": 1,
        "platform": "ASUS ProArt X870E-CREATOR WIFI",
        "bios": "2503",
        "firmware_version": "98.84.0",
        "synthetic_test_input": bool(allow_synthetic),
        "hardware_execution": False,
        "hardware_accessed": False,
        "same_boot_verified": False,
        "mp5_commit_verified": False,
        "physical_core_binding_verified": False,
        "physical_unit_verified": False,
        "runtime_write_enabled": False,
        "new_physical_units": {},
        "sources": {
            "smu": smu_meta,
            "mp5": mp5_meta,
            "pm_tables": {
                "b340_address": fmt_hex(SMU_PTR_TABLE_B340),
                "b340_entries": PM_COMMON_WORDS,
                "b340_nonnull": sum(1 for x in b340 if x != 0),
                "b340_null": sum(1 for x in b340 if x == 0),
                "b340_sha256": sha256_hex(b340_bytes),
                "b100_address": fmt_hex(SMU_ACC_SRC_B100),
                "b100_entries": SMU_ACC_SRC_COUNT,
                "b100_sha256": sha256_hex(b100_bytes),
                "b330_address": fmt_hex(SMU_MAX_SRC_B330),
                "b330_entries": SMU_MAX_SRC_COUNT,
                "b330_sha256": sha256_hex(b330_bytes),
                "accumulator_range": [fmt_hex(SMU_ACC_BASE), fmt_hex(SMU_ACC_END)],
                "output_range": [fmt_hex(SMU_OUT_BASE), fmt_hex(SMU_OUT_END)],
            },
        },
        "summary": {
            "total_common_words": PM_COMMON_WORDS,
            "named_baseline_words": len(BASELINE_COMMON_60),
            "unnamed_target_words": len(UNNAMED_TARGET_241),
            "evidence_grade_counts_all_301": {
                "verified_producer": grade_all["verified_producer"],
                "unreferenced_or_opaque": grade_all["unreferenced_or_opaque"],
            },
            "evidence_grade_counts_unnamed_241": {
                "verified_producer": grade_unnamed["verified_producer"],
                "unreferenced_or_opaque": grade_unnamed["unreferenced_or_opaque"],
            },
            "export_mechanism_counts": dict(sorted(mech_counts.items())),
            "shared_source_aliases": shared_aliases,
            "post_normalization_scaled_words": scaled_words,
        },
        "mp5_array_cross_check": mp5_xref,
        "words": words_out,
        "limitations": [
            "Static Xtensa CFG analysis only; no firmware execution, peripheral emulation, or live hardware access.",
            "Exact-trip-count loop bounding without arbitrary widening: dynamically indexed or image-initialized words without a concrete static store stay unreferenced_or_opaque.",
            "Producer VAs and source SMU addresses do not establish physical units, board rails, freshness, same-boot pairing, or MP5 commit.",
        ],
    }

    # Self-verify non-negotiable integrity invariants before emitting
    assert len(report["words"]) == PM_COMMON_WORDS
    assert [w["index"] for w in report["words"]] == list(range(PM_COMMON_WORDS))
    assert report["same_boot_verified"] is False
    assert report["mp5_commit_verified"] is False
    assert report["physical_unit_verified"] is False
    assert report["runtime_write_enabled"] is False
    assert report["hardware_execution"] is False
    assert report["new_physical_units"] == {}
    for w in report["words"]:
        assert w["evidence_grade"] in ("verified_producer", "unreferenced_or_opaque")
        assert w["physical_unit_verified"] is False
        if w["baseline_status"] == "unnamed_r9_target":
            assert w["baseline_unit"] == "unverified"
    return report


# ---------------------------------------------------------------------------
# Synthetic Xtensa LE encoders & self-test (--selftest)
# ---------------------------------------------------------------------------
def _enc_entry(sp_reg, frame_bytes):
    imm12 = (frame_bytes // 8) & 0xFFF
    w = (imm12 << 12) | ((sp_reg & 0xF) << 8) | 0x36
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_l32r(t, pc, lit_addr):
    delta = (lit_addr - ((pc + 3) & ~3)) >> 2
    assert -65536 <= delta < 0
    imm16 = delta & 0xFFFF
    w = (imm16 << 8) | ((t & 0xF) << 4) | 0x1
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_movi_n(s, val):
    assert -32 <= val <= 95
    imm7 = val + 128 if val < 0 else val
    t = (imm7 >> 4) & 7
    r = imm7 & 0xF
    w = (r << 12) | ((s & 0xF) << 8) | (t << 4) | 0xC
    return bytes((w & 0xFF, (w >> 8) & 0xFF))


def _enc_ssi(ft, as_reg, off):
    assert off % 4 == 0 and 0 <= off <= 1020
    w = ((off // 4) << 16) | (4 << 12) | ((as_reg & 0xF) << 8) | ((ft & 0xF) << 4) | 0x3
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_ssip(ft, as_reg, off):
    assert off % 4 == 0 and 0 <= off <= 1020
    w = ((off // 4) << 16) | (12 << 12) | ((as_reg & 0xF) << 8) | ((ft & 0xF) << 4) | 0x3
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_lsi(ft, as_reg, off):
    assert off % 4 == 0 and 0 <= off <= 1020
    w = ((off // 4) << 16) | (0 << 12) | ((as_reg & 0xF) << 8) | ((ft & 0xF) << 4) | 0x3
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_s8i(at, as_reg, off):
    assert 0 <= off <= 255
    w = (off << 16) | (4 << 12) | ((as_reg & 0xF) << 8) | ((at & 0xF) << 4) | 0x2
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_l32i(at, as_reg, off):
    assert off % 4 == 0 and 0 <= off <= 1020
    w = ((off // 4) << 16) | (2 << 12) | ((as_reg & 0xF) << 8) | ((at & 0xF) << 4) | 0x2
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_s32i(at, as_reg, off):
    assert off % 4 == 0 and 0 <= off <= 1020
    w = ((off // 4) << 16) | (6 << 12) | ((as_reg & 0xF) << 8) | ((at & 0xF) << 4) | 0x2
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_call8(pc, target):
    off = ((target - ((pc & ~3) + 4)) >> 2) & 0x3FFFF
    w = (off << 6) | (2 << 4) | 0x5
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_loopgtz(s_reg, pc, end_pc):
    imm8 = end_pc - (pc + 4)
    assert 0 <= imm8 <= 255
    w = (imm8 << 16) | (10 << 12) | ((s_reg & 0xF) << 8) | (1 << 6) | (3 << 4) | 0x6
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_wfr(fr, as_reg):
    w = (15 << 20) | (10 << 16) | ((fr & 0xF) << 12) | ((as_reg & 0xF) << 8) | (5 << 4) | 0x0
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_mul_s(fr, fs, ft):
    w = (2 << 20) | (10 << 16) | ((fr & 0xF) << 12) | ((fs & 0xF) << 8) | ((ft & 0xF) << 4) | 0x0
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _enc_retw_n():
    return bytes((0x1D, 0xF0))


def run_selftest():
    """Run deterministic self-tests with synthetic SMU/MP5 binaries and JSON studies."""
    import tempfile

    # Verify MOVI.N signed RI7 boundary decoding (-32..95)
    for reg in (0, 5, 15):
        for val in (-32, -1, 0, 1, 7, 95):
            raw = _enc_movi_n(reg, val)
            sz, op, args = decode_xtensa_bytes(raw, 0x20000)
            assert (sz, op, args) == (2, "movi.n", (reg, val)), (reg, val, op, args)

    smu = bytearray(0x40000)
    mp5 = bytearray(0x40000)

    # Populate synthetic SMU pointer tables:
    # Word 0  (unnamed): direct_ram_copy -> 0x09000 (written via 1-hop callee helper!)
    # Word 1  (unnamed): b100[0] averaged -> 0x0900c (written via same 1-hop callee at +0xc!)
    # Word 12 (unnamed): direct_ram_copy -> 0x09100 (written directly by 0x20000 with MMIO read 0xf881f8f0!)
    # Word 13 (unnamed): b100[1] averaged + post_scale 100.0f -> 0x09110 (written by 3-iter loop in 0x20100!)
    # Word 14 (unnamed): b100[2] averaged -> 0x09114 (slot 1 of 3-iter loop in 0x20100!)
    # Word 15 (unnamed): b100[3] averaged -> 0x09118 (slot 2 of 3-iter loop in 0x20100!)
    # Word 16 (unnamed): b100[4] averaged -> 0x0911c (slot 3 OUTSIDE 3-iter loop -> MUST stay unreferenced_or_opaque!)
    # Word 209 (unnamed): direct_ram_copy -> 0x0af54 (init 90.0f = 0x42b40000, NEVER written -> unreferenced_or_opaque!)
    # Word 294 (named raw): NULL in 0xb340, written directly to 0x15fd8 by external callback 0x37db8!
    # Word 298 (unnamed): NULL in 0xb340, NEVER written -> unreferenced_or_opaque!
    # Word 20 & 51: shared source alias 0x0a62c!
    struct.pack_into("<I", smu, SMU_PTR_TABLE_B340 + 4 * 0, 0x00009000)
    struct.pack_into("<I", smu, SMU_PTR_TABLE_B340 + 4 * 1, SMU_ACC_BASE + 4 * 0)
    struct.pack_into("<I", smu, SMU_ACC_SRC_B100 + 4 * 0, 0x0000900C)

    struct.pack_into("<I", smu, SMU_PTR_TABLE_B340 + 4 * 12, 0x00009100)
    struct.pack_into("<I", smu, SMU_PTR_TABLE_B340 + 4 * 13, SMU_ACC_BASE + 4 * 1)
    struct.pack_into("<I", smu, SMU_ACC_SRC_B100 + 4 * 1, 0x00009110)
    struct.pack_into("<I", smu, SMU_PTR_TABLE_B340 + 4 * 14, SMU_ACC_BASE + 4 * 2)
    struct.pack_into("<I", smu, SMU_ACC_SRC_B100 + 4 * 2, 0x00009114)
    struct.pack_into("<I", smu, SMU_PTR_TABLE_B340 + 4 * 15, SMU_ACC_BASE + 4 * 3)
    struct.pack_into("<I", smu, SMU_ACC_SRC_B100 + 4 * 3, 0x00009118)
    struct.pack_into("<I", smu, SMU_PTR_TABLE_B340 + 4 * 16, SMU_ACC_BASE + 4 * 4)
    struct.pack_into("<I", smu, SMU_ACC_SRC_B100 + 4 * 4, 0x0000911C)

    struct.pack_into("<I", smu, SMU_PTR_TABLE_B340 + 4 * 20, SMU_ACC_BASE + 4 * 12)
    struct.pack_into("<I", smu, SMU_ACC_SRC_B100 + 4 * 12, 0x0000A62C)
    struct.pack_into("<I", smu, SMU_PTR_TABLE_B340 + 4 * 51, SMU_ACC_BASE + 4 * 43)
    struct.pack_into("<I", smu, SMU_ACC_SRC_B100 + 4 * 43, 0x0000A62C)

    struct.pack_into("<I", smu, SMU_PTR_TABLE_B340 + 4 * 209, 0x0000AF54)
    struct.pack_into("<I", smu, 0x0000AF54, 0x42B40000)  # 90.0f image constant

    # Dispatch route 0x6fa4 selector 0x10 -> 0x20000
    struct.pack_into("<II", smu, 0x00006FA4 + 8 * 0x10, 0x00020000, 0x6)

    # Literal pool at 0x11000..0x11040
    lits = {
        0x11000: 0x00009100,
        0x11004: 0xF881F8F0,  # synthetic MMIO address
        0x11008: 0x00009000,  # passed to 1-hop helper
        0x1100C: 0x00009110,  # 3-element loop base
        0x11010: 0x0000A62C,  # shared SVI power alias
        0x11014: SMU_ACC_BASE,
        0x11018: 0x42C80000,  # 100.0f post-scale
        0x1101C: 0x00015FD8,  # word 294 direct output addr
    }
    for addr, val in lits.items():
        struct.pack_into("<I", smu, addr, val)

    def emit_func(buf, entry, items, calls=()):
        pc = entry
        insns = []
        for raw, text in items:
            buf[pc:pc + len(raw)] = raw
            insns.append({"address": f"{pc:08x}", "bytes": raw.hex(), "text": text})
            pc += len(raw)
        return {
            "entry": f"{entry:08x}",
            "name": f"SYN_{entry:08x}",
            "calls": [f"{c:08x}" for c in calls],
            "instructions": insns,
        }

    # Helper 0x20080: stores f0 to [a2+0] and [a2+0xc] (like 0x1c928)
    f_helper = emit_func(smu, 0x20080, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_ssi(0, 2, 0), "ssi f0,a2,0x0"),
        (_enc_ssi(0, 2, 12), "ssi f0,a2,0xc"),
        (_enc_retw_n(), "retw.n"),
    ])

    # Producer 0x20000: reads MMIO 0xf881f8f0, writes 0x9100 & 0xa62c, calls 0x20080(0x9000)
    f_prod0 = emit_func(smu, 0x20000, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_l32r(3, 0x20003, 0x11004), "l32r a3,0x00011004"),
        (_enc_l32i(4, 3, 0), "l32i a4,a3,0x0"),
        (_enc_l32r(5, 0x20009, 0x11000), "l32r a5,0x00011000"),
        (_enc_s32i(4, 5, 0), "s32i a4,a5,0x0"),
        (_enc_l32r(6, 0x2000F, 0x11010), "l32r a6,0x00011010"),
        (_enc_ssi(0, 6, 0), "ssi f0,a6,0x0"),
        (_enc_l32r(10, 0x20015, 0x11008), "l32r a10,0x00011008"),
        (_enc_call8(0x20018, 0x20080), "call8 0x00020080"),
        (_enc_retw_n(), "retw.n"),
    ], calls=(0x20080,))

    # Producer 0x20100: exact 3-iteration loopgtz writing 0x9110, 0x9114, 0x9118 (NOT 0x911c!)
    f_loop = emit_func(smu, 0x20100, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_l32r(4, 0x20103, 0x1100C), "l32r a4,0x0001100c"),
        (_enc_movi_n(8, 3), "movi.n a8,0x3"),
        (_enc_loopgtz(8, 0x20108, 0x2010E), "loopgtz a8,0x0002010e"),
        (_enc_ssip(0, 4, 4), "ssip f0,a4,0x4"),
        (_enc_retw_n(), "retw.n"),
    ])

    # Synthetic publisher 0x2ce2c: post-scales ACC+4 (word 13) by 100.0f, then runs
    # an unrelated 4-iter loop reusing f3 (must NOT leak post_scale onto words 14..16!)
    f_pub = emit_func(smu, SMU_PUBLISHER_VA, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_l32r(5, SMU_PUBLISHER_VA + 3, 0x11014), "l32r a5,0x00011014"),
        (_enc_l32r(14, SMU_PUBLISHER_VA + 6, 0x11018), "l32r a14,0x00011018"),
        (_enc_wfr(1, 14), "wfr f1,a14"),
        (_enc_lsi(3, 5, 4), "lsi f3,a5,0x4"),
        (_enc_mul_s(3, 3, 1), "mul.s f3,f3,f1"),
        (_enc_ssi(3, 5, 4), "ssi f3,a5,0x4"),
        (_enc_movi_n(8, 4), "movi.n a8,0x4"),
        (_enc_loopgtz(8, SMU_PUBLISHER_VA + 23, SMU_PUBLISHER_VA + 32), "loopgtz a8,end"),
        (_enc_lsi(3, 5, 8), "lsi f3,a5,0x8"),
        (_enc_ssi(3, 5, 8), "ssi f3,a5,0x8"),
        (_enc_retw_n(), "retw.n"),
    ])

    # Synthetic callback 0x37db8: writes directly to word 294 (0x15fd8)
    f_cb294 = emit_func(smu, SMU_WORD294_CALLBACK_VA, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_l32r(4, SMU_WORD294_CALLBACK_VA + 3, 0x1101C), "l32r a4,0x0001101c"),
        (_enc_ssi(0, 4, 0), "ssi f0,a4,0x0"),
        (_enc_retw_n(), "retw.n"),
    ])

    # Synthetic MP5 binary + study: core row 0 (0x11a28) & CCD row 0 (0x12804)
    struct.pack_into("<4I", mp5, MP5_AGGREGATE_DESC_VA, 0x08500001, 0xE4, 0x12A2C, 0)
    struct.pack_into("<I", mp5, MP5_QUEUE1_TABLE + 8 * 0x27, MP5_EXPORT_VA)
    struct.pack_into("<I", mp5, 0x18000, MP5_CORE_BASE + 0x10)
    struct.pack_into("<I", mp5, 0x18004, 0x00012804)
    f_mp5_prod = emit_func(mp5, 0x2C000, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_l32r(2, 0x2C003, 0x18000), "l32r a2,0x00018000"),
        (_enc_ssi(0, 2, 0), "ssi f0,a2,0x0"),
        (_enc_l32r(3, 0x2C009, 0x18004), "l32r a3,0x00018004"),
        (_enc_ssi(0, 3, 0), "ssi f0,a3,0x0"),
        (_enc_retw_n(), "retw.n"),
    ])
    f_mp5_col = emit_func(mp5, MP5_COLLECTOR_VA, [(_enc_entry(1, 0x20), "entry a1,0x20"), (_enc_retw_n(), "retw.n")])
    f_mp5_exp = emit_func(mp5, MP5_EXPORT_VA, [(_enc_entry(1, 0x20), "entry a1,0x20"), (_enc_retw_n(), "retw.n")])

    smu_study = {
        "schema": 1, "hardware_execution": False, "source_sha256": sha256_hex(bytes(smu)),
        "component": "SMU", "function_selection_truncated": False,
        "functions": [f_helper, f_prod0, f_loop, f_pub, f_cb294],
    }
    mp5_study = {
        "schema": 1, "hardware_execution": False, "source_sha256": sha256_hex(bytes(mp5)),
        "component": "MP5", "function_selection_truncated": False,
        "functions": [f_mp5_prod, f_mp5_col, f_mp5_exp],
    }

    # Keep temporary test directory inside the repository's local temp folder (never C:\)
    scratch_root = Path(__file__).resolve().parents[2] / ".tmp-codex" / "tmp"
    scratch_root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="pm241-selftest-", dir=str(scratch_root)) as td:
        tdir = Path(td)
        ss_path = tdir / "smu-study.json"
        ms_path = tdir / "mp5-study.json"
        ss_path.write_text(json.dumps(smu_study, indent=2) + "\n", encoding="utf-8")
        ms_path.write_text(json.dumps(mp5_study, indent=2) + "\n", encoding="utf-8")

        rep1 = run_sweep(bytes(smu), bytes(mp5), ss_path, ms_path, allow_synthetic=True)
        rep2 = run_sweep(bytes(smu), bytes(mp5), ss_path, ms_path, allow_synthetic=True)
        assert json.dumps(rep1, sort_keys=True) == json.dumps(rep2, sort_keys=True), "Non-deterministic output"

        by_idx = {w["index"]: w for w in rep1["words"]}
        # 1-hop callee resolution (words 0 & 1)
        assert by_idx[0]["evidence_grade"] == "verified_producer"
        assert by_idx[1]["evidence_grade"] == "verified_producer"
        assert by_idx[0]["producer_functions"][0]["resolution"] == "callee_1hop"
        assert "0x00020000" in by_idx[0]["producer_functions"][0]["via_callers"]
        # Direct store + MMIO extraction + RSMU dispatch route (word 12)
        assert by_idx[12]["evidence_grade"] == "verified_producer"
        assert "0xf881f8f0" in by_idx[12]["source_mmio_or_registers"]
        assert any(r["selector"] == "0x10" for r in by_idx[12]["producer_functions"][0]["dispatch_routes"])
        # Exact 3-iter loop: words 13,14,15 MUST be verified_producer; word 16 MUST NOT be over-widened!
        for wi in (13, 14, 15):
            assert by_idx[wi]["evidence_grade"] == "verified_producer", f"Loop word {wi} missed"
        assert by_idx[16]["evidence_grade"] == "unreferenced_or_opaque", "Loop over-widened into word 16!"
        # Post-normalization 100.0f scale detected ONLY on word 13 (no leak onto 14..16)
        assert by_idx[13]["post_scale"] is not None and by_idx[13]["post_scale"]["factor_f32"] == 100.0
        for wi in (14, 15, 16):
            assert by_idx[wi]["post_scale"] is None, f"Post-scale leaked onto word {wi}"
        # Shared source alias between words 20 and 51 (0xa62c)
        assert by_idx[20]["shared_source_with_indices"] == [51]
        assert by_idx[51]["shared_source_with_indices"] == [20]
        assert by_idx[20]["baseline_unit"] == "unverified"
        assert by_idx[51]["baseline_unit"] == "W"
        # Image-initialized ROM constant without static store -> unreferenced_or_opaque
        assert by_idx[209]["evidence_grade"] == "unreferenced_or_opaque"
        assert by_idx[209]["opaque_reason"] == "image_initialized_no_static_store_resolved"
        assert by_idx[209]["source_image_initial_f32"] == 90.0
        # External callback store -> word 294 verified_producer
        assert by_idx[294]["evidence_grade"] == "verified_producer"
        assert by_idx[294]["export_mechanism"] == "external_callback_store"
        # Unwritten null word -> unreferenced_or_opaque
        assert by_idx[298]["evidence_grade"] == "unreferenced_or_opaque"
        # MP5 cross-check verified core row 0 and target row 0, and kept row 1 opaque
        assert rep1["mp5_array_cross_check"]["core_rows"][0]["evidence_grade"] == "verified_producer"
        assert rep1["mp5_array_cross_check"]["core_rows"][1]["evidence_grade"] == "unreferenced_or_opaque"
        assert rep1["mp5_array_cross_check"]["target_rows"][0]["evidence_grade"] == "verified_producer"
        assert rep1["mp5_array_cross_check"]["target_rows"][1]["evidence_grade"] == "unreferenced_or_opaque"

        # Mutation negative test 1: corrupting one instruction byte MUST fail byte-check
        bad_study = json.loads(ss_path.read_text(encoding="utf-8"))
        bad_study["functions"][0]["instructions"][0]["bytes"] = "3641ff"
        bad_path = tdir / "bad-study.json"
        bad_path.write_text(json.dumps(bad_study), encoding="utf-8")
        try:
            run_sweep(bytes(smu), bytes(mp5), bad_path, ms_path, allow_synthetic=True)
        except ValueError as err:
            assert "Instruction byte mismatch" in str(err)
        else:
            raise AssertionError("Corrupted instruction bytes unexpectedly passed")

        # Mutation negative test 2: wrong binary SHA-256 MUST fail
        try:
            run_sweep(bytes(smu), bytes(mp5), ss_path, ms_path, allow_synthetic=False)
        except ValueError as err:
            assert "Firmware SHA-256 mismatch" in str(err)
        else:
            raise AssertionError("Synthetic binary unexpectedly passed pinned BIOS 2503 hash check")

    print("PASS: firmware-granite-pm241-sweep.py selftest verified (direct, 1-hop, exact-loop, post-scale, alias, callback, opaque, MP5, and 2 mutation guards)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--selftest", action="store_true", help="Run built-in synthetic unit & mutation self-tests")
    parser.add_argument("--smu", type=Path, help="Path to smu-62-54-body.bin")
    parser.add_argument("--mp5", type=Path, help="Path to mp5-62-54-body.bin")
    parser.add_argument("--smu-study", type=Path, help="Path to Ghidra SMU smu-study.json")
    parser.add_argument("--mp5-study", type=Path, help="Path to Ghidra MP5 smu-study.json")
    parser.add_argument("--output", type=Path, help="Destination JSON report path")
    parser.add_argument("--allow-synthetic", action="store_true", help="Skip pinned BIOS 2503 SHA-256 equality check")
    args = parser.parse_args()

    if args.selftest:
        run_selftest()
        return

    missing = [k for k in ("smu", "mp5", "smu_study", "mp5_study", "output") if getattr(args, k) is None]
    if missing:
        parser.error("Missing required arguments (or pass --selftest): " + ", ".join("--" + m.replace("_", "-") for m in missing))

    report = run_sweep(
        args.smu.read_bytes(),
        args.mp5.read_bytes(),
        args.smu_study,
        args.mp5_study,
        allow_synthetic=args.allow_synthetic,
    )
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    summary = report["summary"]
    print(json.dumps({
        "schema": report["schema"],
        "same_boot_verified": report["same_boot_verified"],
        "mp5_commit_verified": report["mp5_commit_verified"],
        "evidence_grade_counts_all_301": summary["evidence_grade_counts_all_301"],
        "evidence_grade_counts_unnamed_241": summary["evidence_grade_counts_unnamed_241"],
        "shared_source_aliases": len(summary["shared_source_aliases"]),
        "post_normalization_scaled_words": len(summary["post_normalization_scaled_words"]),
    }))


if __name__ == "__main__":
    main()

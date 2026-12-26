#!/usr/bin/env python3
"""Deep static Xtensa LE resolution of Granite Ridge's 17 opaque PM words & 2 opaque MP5 rows.

Builds on the R9 `granite-pm241-sweep.json` baseline (ASUS ProArt X870E-CREATOR
WIFI BIOS 2503, SMU/MP5 98.84.0) to attack the remaining:
  - 17 opaque unnamed common PM words:
      * 4 stack-spilled DPM domain 1 policy slots (`139, 140, 143, 144`)
      * 7 controller-descriptor-indexed 1.52f voltage-cap slots (`41..47`)
      * 6 image-initialized ROM threshold constants (`209, 211, 213, 215, 265, 266`)
  - 2 opaque MP5 telemetry array rows:
      * Core row 8 (`0x0000eb2a`, stride `0x520`)
      * Target/CCD row 2 (`0x00008030`)
  - Plus an explicit separate audit of the 8 opaque named baseline words
    (`6`, and DPM domain 0 states 2..3 `73, 74, 78, 81, 82, 85, 86`).

Key static-analysis upgrades over R9 register-only non-relational CFG:
  1. Relational concrete-state Xtensa CFG interpreter (no non-relational
     set-merge loop over-widening on `bnez`/`bnei`/`bltu` loops).
  2. Exact stack-frame slot tracking (`[a1 + imm]`) for stack-spilled loop
     counters and pointers (resolves SMU `0x00033608` 4-trip DPM dom1 loop).
  3. Verified immutable ROM descriptor byte tracking + finite constant-only
     RAM byte domain propagation + `addx4` indexed store resolution (proves
     zero static writers to descriptor slot-index bytes `desc[+2]` across all
     1,796 SMU functions, resolving words `41..47` in `0x00037194`/`0x00037308`).
  4. Automatic byte-level pure-getter function evaluation (directly executes
     verified pure leaf Xtensa helpers such as MP5 `0x00026820` and `0x0002e614`
     including exact `quos` vs `mul16s` Xtensa ISA decoding) + MP5 IRQ table
     `0x0000e650` seeding + multi-hop relational propagation (resolves MP5
     `core[8]` `0x0000eb2a` and `target[2]` `0x00008030`).
  5. Exhaustive negative-proof audit (direct, multi-hop, stack-frame, base-taint
     indexed store scan, truncated-function scan, uncovered-code `l32r` scan,
     and full-image pointer scan) keeping genuinely unwritten ROM threshold
     constants strictly `unreferenced_or_opaque`.

NON-NEGOTIABLE HONESTY INVARIANTS:
  - `hardware_execution = False`, `hardware_accessed = False`
  - `same_boot_verified = False`, `mp5_commit_verified = False`
  - `physical_core_binding_verified = False`, `physical_unit_verified = False`
  - `runtime_write_enabled = False`, `new_physical_units = {}`
"""

import argparse
from collections import defaultdict
import hashlib
import json
import math
from pathlib import Path
import struct
import tempfile

SMU_SHA = "5d7951d30fefea6c5f435ac219fe4879adb0d8f66727211e32af1ff89d6b7596"
MP5_SHA = "fb5d96c17b909cc4f681523ccc931796e27c7457ba5ad637a3d4fce1c78ce556"

SMU_COLLECTOR_VA = 0x0002CC68
SMU_CLEARER_VA = 0x0002CE18
SMU_PUBLISHER_VA = 0x0002CE2C
SMU_EXCLUDED_INFRA = frozenset((SMU_COLLECTOR_VA, SMU_CLEARER_VA, SMU_PUBLISHER_VA))

MP5_COLLECTOR_VA = 0x0002F370
MP5_EXPORT_VA = 0x0002F54C
MP5_EXCLUDED_INFRA = frozenset((MP5_COLLECTOR_VA, MP5_EXPORT_VA))
MP5_IRQ_TABLE_VA = 0x0000E650
MP5_IRQ_ENTRY_SIZE = 0x14
MP5_IRQ_CORE_COUNT = 8

SMU_SMN_HELPER_ARG_REG = {
    0x00002B70: 11,
    0x0001DBD8: 11,
}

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

_B4CONST = (-1, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 16, 32, 64, 128, 256)
_B4CONSTU = (32768, 65536, 2, 3, 4, 5, 6, 7, 8, 10, 12, 16, 32, 64, 128, 256)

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
_COND_BRANCHES = frozenset((
    "beqz", "bnez", "bltz", "bgez", "beqz.n", "bnez.n",
    "beqi", "bnei", "blti", "bgei", "bltui", "bgeui",
    "bf", "bt", "bnone", "beq", "blt", "bltu", "ball",
    "bbc", "bbci", "bany", "bne", "bge", "bgeu", "bnall",
    "bbs", "bbsi",
))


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


def c_div_trunc(num, den):
    """Signed integer division truncated toward zero (Xtensa QUOS semantics)."""
    if den == 0:
        return None
    q = abs(num) // abs(den)
    return -q if ((num < 0) ^ (den < 0)) else q


# ---------------------------------------------------------------------------
# Exact Xtensa LE raw-byte instruction decoder (core + integer div + DE233 FP)
# ---------------------------------------------------------------------------
def decode_xtensa_bytes(raw, pc):
    """Decode one byte-verified Xtensa LE instruction into (size, op, args)."""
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
        if r in (6, 7, 14, 15):
            bit = t | ((r & 1) << 4)
            return 3, b2_ops[r], (s, bit, (pc + 4 + sbits(imm8, 8)) & 0xFFFFFFFF)
        return 3, b2_ops[r], (s, t, (pc + 4 + sbits(imm8, 8)) & 0xFFFFFFFF)
    if op0 == 0:
        if op1 == 0 and op2 == 0:
            if r == 0 and t == 0 and s == 0:
                return 3, "ill", ()
            if r == 2 and s == 0:
                if t == 12:
                    return 3, "memw", ()
                if t == 15:
                    return 3, "nop", ()
            if r == 0 and t == 1:
                return 3, "retw", ()
            if r == 0 and t == 0:
                return 3, "ret", ()
            if r == 0 and t in (12, 13, 14, 15):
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
            if op2 == 12:
                return 3, "mul16u", (r, s, t)
            if op2 == 13:
                return 3, "mul16s", (r, s, t)
        if op1 == 2:
            if op2 == 8:
                return 3, "mull", (r, s, t)
            if op2 == 12:
                return 3, "quou", (r, s, t)
            if op2 == 13:
                return 3, "quos", (r, s, t)
            if op2 == 14:
                return 3, "remu", (r, s, t)
            if op2 == 15:
                return 3, "rems", (r, s, t)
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
# Strict byte-verified study loader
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
    bad_trunc_entries = []
    total_insns = 0
    for fn in study.get("functions", []):
        if "instructions" not in fn:
            continue
        entry = int(fn["entry"], 16)
        if fn.get("bad_instruction_truncation"):
            bad_trunc_entries.append(entry)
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
            "bad_instruction_truncation": bool(fn.get("bad_instruction_truncation", False)),
        }

    meta = {
        "binary_sha256": body_sha,
        "binary_bytes": len(body),
        "study_sha256": study_sha,
        "component": study.get("component"),
        "function_count": len(functions),
        "instruction_count": total_insns,
        "function_selection_truncated": bool(study.get("function_selection_truncated", False)),
        "bad_instruction_truncation_functions": sorted(bad_trunc_entries),
    }
    return functions, meta


# ---------------------------------------------------------------------------
# Automatic byte-level pure-getter verifier & evaluator
# ---------------------------------------------------------------------------
_PURE_LEAF_ALLOWED_OPS = frozenset((
    "entry", "retw", "retw.n", "ret", "ret.n", "nop", "nop.n", "l32r",
    "movi", "movi.n", "mov.n", "addi", "addi.n", "addmi",
    "add", "add.n", "addx2", "addx4", "addx8", "sub", "neg",
    "and", "or", "xor", "slli", "srli", "srai", "extui",
    "mull", "mul16u", "mul16s", "quou", "quos", "remu", "rems",
    "moveqz", "movnez",
))


def find_pure_getters(body, functions, max_insns=24):
    """Identify pure leaf functions (no calls, no RAM loads/stores, no loops).

    Returns {fn_va: callable(arg0_u32) -> u32_or_None} that evaluates the
    function directly from its verified Xtensa instruction stream.
    """
    getters = {}
    for fn_va, fdata in functions.items():
        insns = fdata["instructions"]
        if not insns or len(insns) > max_insns:
            continue
        if fdata["calls"]:
            continue
        if not all(op in _PURE_LEAF_ALLOWED_OPS for _, _, op, _, _ in insns):
            continue
        if not any(op in ("retw", "retw.n", "ret", "ret.n") for _, _, op, _, _ in insns):
            continue

        def _make_eval(fn_insns):
            def _eval(arg0):
                regs = {2: arg0 & 0xFFFFFFFF}
                for _, _, op, args, _ in fn_insns:
                    if op in ("entry", "nop", "nop.n"):
                        continue
                    if op in ("retw", "retw.n", "ret", "ret.n"):
                        return regs.get(2)
                    if op == "l32r":
                        t, lit = args
                        if 0 <= lit <= len(body) - 4:
                            regs[t] = u32_at(body, lit)
                        else:
                            return None
                    elif op in ("movi", "movi.n"):
                        regs[args[0]] = args[1] & 0xFFFFFFFF
                    elif op == "mov.n":
                        if args[1] not in regs:
                            return None
                        regs[args[0]] = regs[args[1]]
                    elif op in ("addi", "addi.n", "addmi"):
                        r, s, imm = args
                        if s not in regs:
                            return None
                        regs[r] = (regs[s] + imm) & 0xFFFFFFFF
                    elif op in ("add", "add.n", "addx2", "addx4", "addx8", "sub"):
                        r, s, t = args
                        if s not in regs or t not in regs:
                            return None
                        mul = {"add": 1, "add.n": 1, "addx2": 2, "addx4": 4, "addx8": 8, "sub": 1}[op]
                        regs[r] = ((regs[s] - regs[t]) if op == "sub" else (mul * regs[s] + regs[t])) & 0xFFFFFFFF
                    elif op == "neg":
                        r, t = args
                        if t not in regs:
                            return None
                        regs[r] = (-regs[t]) & 0xFFFFFFFF
                    elif op in ("and", "or", "xor"):
                        r, s, t = args
                        if s not in regs or t not in regs:
                            return None
                        a, b = regs[s], regs[t]
                        regs[r] = (a & b) if op == "and" else (a | b) if op == "or" else (a ^ b)
                    elif op == "slli":
                        r, s, sh = args
                        if s not in regs:
                            return None
                        regs[r] = (regs[s] << sh) & 0xFFFFFFFF
                    elif op == "srli":
                        r, t, sh = args
                        if t not in regs:
                            return None
                        regs[r] = (regs[t] >> sh) & 0xFFFFFFFF
                    elif op == "srai":
                        r, t, sh = args
                        if t not in regs:
                            return None
                        regs[r] = (sbits(regs[t], 32) >> sh) & 0xFFFFFFFF
                    elif op == "extui":
                        r, t, sh, width = args
                        if t not in regs:
                            return None
                        regs[r] = (regs[t] >> sh) & ((1 << width) - 1)
                    elif op == "mull":
                        r, s, t = args
                        if s not in regs or t not in regs:
                            return None
                        regs[r] = (regs[s] * regs[t]) & 0xFFFFFFFF
                    elif op == "mul16u":
                        r, s, t = args
                        if s not in regs or t not in regs:
                            return None
                        regs[r] = ((regs[s] & 0xFFFF) * (regs[t] & 0xFFFF)) & 0xFFFFFFFF
                    elif op == "mul16s":
                        r, s, t = args
                        if s not in regs or t not in regs:
                            return None
                        regs[r] = (sbits(regs[s] & 0xFFFF, 16) * sbits(regs[t] & 0xFFFF, 16)) & 0xFFFFFFFF
                    elif op == "quou":
                        r, s, t = args
                        if s not in regs or t not in regs or regs[t] == 0:
                            return None
                        regs[r] = (regs[s] // regs[t]) & 0xFFFFFFFF
                    elif op == "quos":
                        r, s, t = args
                        if s not in regs or t not in regs:
                            return None
                        q = c_div_trunc(sbits(regs[s], 32), sbits(regs[t], 32))
                        if q is None:
                            return None
                        regs[r] = q & 0xFFFFFFFF
                    elif op == "remu":
                        r, s, t = args
                        if s not in regs or t not in regs or regs[t] == 0:
                            return None
                        regs[r] = (regs[s] % regs[t]) & 0xFFFFFFFF
                    elif op == "rems":
                        r, s, t = args
                        if s not in regs or t not in regs:
                            return None
                        a, b = sbits(regs[s], 32), sbits(regs[t], 32)
                        q = c_div_trunc(a, b)
                        if q is None:
                            return None
                        regs[r] = (a - q * b) & 0xFFFFFFFF
                    elif op in ("moveqz", "movnez"):
                        r, s, tc = args
                        if tc not in regs:
                            return None
                        cond = (regs[tc] == 0) if op == "moveqz" else (regs[tc] != 0)
                        if cond:
                            if s not in regs:
                                return None
                            regs[r] = regs[s]
                    else:
                        return None
                return None
            return _eval

        getters[fn_va] = _make_eval(insns)
    return getters


# ---------------------------------------------------------------------------
# Relational concrete-state Xtensa CFG interpreter (with stack frame & ROM bytes)
# ---------------------------------------------------------------------------
def analyze_relational(
    body,
    fn_entry,
    insns,
    ram_lo,
    ram_hi,
    init_state=None,
    smn_helpers=None,
    pure_getters=None,
    immutable_ram_bytes=None,
    const_byte_domains=None,
    max_states_per_pc=64,
    max_steps=8000,
):
    """Exact relational concrete-state Xtensa CFG interpreter.

    Each worklist state pairs concrete partial maps for:
      - integer registers (`regs`: reg_idx -> u32),
      - stack frame slots (`stk`: sp_offset -> u32),
      - local RAM byte writes (`lmem`: ram_addr -> u8) within the function,
      - active zero-overhead hardware loop context (`lctx`).

    Back-edges are NEVER taken speculatively on unknown conditions, eliminating
    non-relational set-merge loop over-widening completely.
    """
    n = len(insns)
    if n == 0:
        return {
            "stores": [],
            "loads": [],
            "calls": [],
            "mmio_refs": set(),
            "byte_writes": [],
            "used_immutable_bytes": set(),
            "used_domain_bytes": set(),
            "pure_getter_calls": set(),
            "truncated": False,
        }

    idx_by_pc = {ins[0]: i for i, ins in enumerate(insns)}
    smn_helpers = smn_helpers or {}
    pure_getters = pure_getters or {}
    immutable_ram_bytes = immutable_ram_bytes or set()
    const_byte_domains = const_byte_domains or {}

    init_regs = dict(init_state) if init_state else {}
    seen = defaultdict(set)
    start_key = (frozenset(init_regs.items()), frozenset(), frozenset(), None)
    seen[0].add(start_key)
    work = [(0, init_regs, {}, {}, None)]

    stores = []
    loads = []
    calls = []
    byte_writes = []  # (ea, concrete_val_or_None)
    unresolved_store_pcs = set()
    mmio_refs = set()
    used_immutable_bytes = set()
    used_domain_bytes = set()
    pure_getter_calls = set()
    steps = 0
    truncated = False

    def enqueue(nxt_i, regs, stk, lmem, lctx):
        nonlocal truncated
        if nxt_i is None or nxt_i < 0 or nxt_i >= n:
            return
        key = (frozenset(regs.items()), frozenset(stk.items()), frozenset(lmem.items()), lctx)
        s = seen[nxt_i]
        if key in s:
            return
        if len(s) >= max_states_per_pc:
            truncated = True
            return
        s.add(key)
        work.append((nxt_i, dict(regs), dict(stk), dict(lmem), lctx))

    while work:
        if steps >= max_steps:
            truncated = True
            break
        steps += 1
        i, regs, stk, lmem, lctx = work.pop(0)
        pc, sz, op, args, _ = insns[i]
        nxt_pc = (pc + sz) & 0xFFFFFFFF
        nxt_i = idx_by_pc.get(nxt_pc)

        def step_ft(r2, s2, m2, l2):
            if l2 is not None and nxt_pc == l2[1]:
                hdr, epc, rem = l2
                if rem > 0:
                    enqueue(hdr, r2, s2, m2, (hdr, epc, rem - 1))
                else:
                    enqueue(nxt_i, r2, s2, m2, None)
            else:
                enqueue(nxt_i, r2, s2, m2, l2)

        if op in ("retw", "retw.n", "ret", "ret.n", "ill"):
            continue
        if op == "memw":
            # Memory barrier / volatile sync: hardware or ISRs may update RAM
            lmem.clear()
            step_ft(regs, stk, lmem, lctx)
            continue
        if op == "j":
            ti = idx_by_pc.get(args[0])
            if ti is not None:
                enqueue(ti, regs, stk, lmem, lctx)
            continue

        if op == "l32r":
            t, lit = args
            if 0 <= lit <= len(body) - 4:
                regs[t] = u32_at(body, lit)
            else:
                regs.pop(t, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op in ("movi", "movi.n"):
            regs[args[0]] = args[1] & 0xFFFFFFFF
            step_ft(regs, stk, lmem, lctx)
            continue
        if op == "mov.n":
            dst, src = args
            if src in regs:
                regs[dst] = regs[src]
            else:
                regs.pop(dst, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op in ("addi", "addi.n", "addmi"):
            r, s, imm = args
            if s != 1 and s in regs:
                regs[r] = (regs[s] + imm) & 0xFFFFFFFF
            else:
                regs.pop(r, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op in ("add", "add.n", "addx2", "addx4", "addx8", "sub"):
            r, s, t = args
            if s in regs and t in regs:
                mul = {"add": 1, "add.n": 1, "addx2": 2, "addx4": 4, "addx8": 8, "sub": 1}[op]
                regs[r] = ((regs[s] - regs[t]) if op == "sub" else (mul * regs[s] + regs[t])) & 0xFFFFFFFF
            else:
                regs.pop(r, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op == "neg":
            r, t = args
            if t in regs:
                regs[r] = (-regs[t]) & 0xFFFFFFFF
            else:
                regs.pop(r, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op in ("and", "or", "xor"):
            r, s, t = args
            if op == "or" and s == t:
                if s in regs:
                    regs[r] = regs[s]
                else:
                    regs.pop(r, None)
            elif s in regs and t in regs:
                a, b = regs[s], regs[t]
                regs[r] = (a & b) if op == "and" else (a | b) if op == "or" else (a ^ b)
            else:
                regs.pop(r, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op == "slli":
            r, s, sh = args
            if s in regs:
                regs[r] = (regs[s] << sh) & 0xFFFFFFFF
            else:
                regs.pop(r, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op == "srli":
            r, t, sh = args
            if t in regs:
                regs[r] = (regs[t] >> sh) & 0xFFFFFFFF
            else:
                regs.pop(r, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op == "srai":
            r, t, sh = args
            if t in regs:
                regs[r] = (sbits(regs[t], 32) >> sh) & 0xFFFFFFFF
            else:
                regs.pop(r, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op == "extui":
            r, t, sh, width = args
            if t in regs:
                regs[r] = (regs[t] >> sh) & ((1 << width) - 1)
            else:
                regs.pop(r, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op in ("mull", "mul16u", "mul16s", "quou", "quos", "remu", "rems"):
            r, s, t = args
            val = None
            if s in regs and t in regs:
                a, b = regs[s], regs[t]
                if op == "mull":
                    val = (a * b) & 0xFFFFFFFF
                elif op == "mul16u":
                    val = ((a & 0xFFFF) * (b & 0xFFFF)) & 0xFFFFFFFF
                elif op == "mul16s":
                    val = (sbits(a & 0xFFFF, 16) * sbits(b & 0xFFFF, 16)) & 0xFFFFFFFF
                elif op == "quou" and b != 0:
                    val = (a // b) & 0xFFFFFFFF
                elif op == "quos":
                    q = c_div_trunc(sbits(a, 32), sbits(b, 32))
                    val = (q & 0xFFFFFFFF) if q is not None else None
                elif op == "remu" and b != 0:
                    val = (a % b) & 0xFFFFFFFF
                elif op == "rems":
                    sa, sb = sbits(a, 32), sbits(b, 32)
                    q = c_div_trunc(sa, sb)
                    val = ((sa - q * sb) & 0xFFFFFFFF) if q is not None else None
            if val is not None:
                regs[r] = val
            else:
                regs.pop(r, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op in ("loop", "loopnez", "loopgtz"):
            s_reg, end_pc = args
            if s_reg in regs:
                cnt = regs[s_reg]
                if op == "loopgtz" and sbits(cnt, 32) <= 0:
                    enqueue(idx_by_pc.get(end_pc), regs, stk, lmem, None)
                elif op == "loopnez" and cnt == 0:
                    enqueue(idx_by_pc.get(end_pc), regs, stk, lmem, None)
                elif 1 <= cnt <= 64 and i + 1 < n:
                    enqueue(i + 1, regs, stk, lmem, (i + 1, end_pc, cnt - 1))
                else:
                    enqueue(i + 1, regs, stk, lmem, None)
            else:
                enqueue(i + 1, regs, stk, lmem, None)
            continue
        if op in _LOAD_WIDTHS:
            width, fmt = _LOAD_WIDTHS[op]
            if op in ("lsx", "lsxp"):
                _, s, t = args
                if s in regs and t in regs:
                    ea = (regs[s] + regs[t]) & 0xFFFFFFFF
                    loads.append((fn_entry, pc, op, width, fmt, ea))
                    if ea >= 0x01000000 and ea != 0xFFFFFFFF:
                        mmio_refs.add(ea)
                    if op == "lsxp":
                        regs[s] = ea
                elif op == "lsxp":
                    regs.pop(s, None)
                step_ft(regs, stk, lmem, lctx)
                continue

            t, s, off = args
            eff = 0 if op == "lsip" else off
            if s == 1 and op in ("l32i", "l32i.n", "l16ui", "l8ui"):
                if off in stk:
                    v = stk[off]
                    if op == "l8ui":
                        v &= 0xFF
                    elif op == "l16ui":
                        v &= 0xFFFF
                    regs[t] = v
                else:
                    regs.pop(t, None)
                step_ft(regs, stk, lmem, lctx)
                continue

            forked = False
            if s in regs:
                ea = (regs[s] + eff) & 0xFFFFFFFF
                loads.append((fn_entry, pc, op, width, fmt, ea))
                if ea >= 0x01000000 and ea != 0xFFFFFFFF:
                    mmio_refs.add(ea)
                if op == "lsip":
                    regs[s] = (regs[s] + off) & 0xFFFFFFFF
                if op == "l8ui" and ram_lo <= ea < ram_hi and ea < len(body):
                    if ea in lmem:
                        regs[t] = lmem[ea]
                        forked = True
                        step_ft(regs, stk, lmem, lctx)
                    elif ea in immutable_ram_bytes:
                        regs[t] = body[ea]
                        used_immutable_bytes.add(ea)
                        forked = True
                        step_ft(regs, stk, lmem, lctx)
                    elif ea in const_byte_domains:
                        used_domain_bytes.add(ea)
                        forked = True
                        for dv in sorted(const_byte_domains[ea]):
                            r_branch = dict(regs)
                            r_branch[t] = dv
                            step_ft(r_branch, stk, lmem, lctx)
            elif op == "lsip":
                regs.pop(s, None)
            if not forked:
                if op not in ("lsi", "lsip"):
                    regs.pop(t, None)
                step_ft(regs, stk, lmem, lctx)
            continue
        if op in _STORE_WIDTHS:
            width, fmt = _STORE_WIDTHS[op]
            if op in ("ssx", "ssxp"):
                _, s, t = args
                if s in regs and t in regs:
                    ea = (regs[s] + regs[t]) & 0xFFFFFFFF
                    stores.append((fn_entry, pc, op, width, fmt, ea))
                    if ea >= 0x01000000 and ea != 0xFFFFFFFF:
                        mmio_refs.add(ea)
                    if op == "ssxp":
                        regs[s] = ea
                else:
                    unresolved_store_pcs.add(pc)
                    if op == "ssxp":
                        regs.pop(s, None)
            else:
                t_val, s, off = args
                eff = 0 if op == "ssip" else off
                if s == 1:
                    if op in ("s32i", "s32i.n", "s16i", "s8i") and t_val in regs:
                        v = regs[t_val]
                        if op == "s8i":
                            v &= 0xFF
                        elif op == "s16i":
                            v &= 0xFFFF
                        stk[off] = v
                    else:
                        stk.pop(off, None)
                else:
                    if s in regs:
                        ea = (regs[s] + eff) & 0xFFFFFFFF
                        stores.append((fn_entry, pc, op, width, fmt, ea))
                        if ea >= 0x01000000 and ea != 0xFFFFFFFF:
                            mmio_refs.add(ea)
                        if op == "s8i" and ram_lo <= ea < ram_hi:
                            val_b = (regs[t_val] & 0xFF) if t_val in regs else None
                            byte_writes.append((ea, val_b))
                            if val_b is not None:
                                lmem[ea] = val_b
                            else:
                                lmem.pop(ea, None)
                        elif ram_lo <= ea < ram_hi:
                            for b in range(width):
                                byte_writes.append((ea + b, None))
                                lmem.pop(ea + b, None)
                        if op == "ssip":
                            regs[s] = (regs[s] + off) & 0xFFFFFFFF
                    else:
                        unresolved_store_pcs.add(pc)
                        if op == "ssip":
                            regs.pop(s, None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op in ("call4", "call8", "call12", "call0"):
            tgt = args[0]
            if tgt in smn_helpers:
                ar = smn_helpers[tgt]
                if ar in regs and regs[ar] >= 0x01000000 and regs[ar] != 0xFFFFFFFF:
                    mmio_refs.add(regs[ar])
            win = 8 if op == "call8" else 4 if op == "call4" else 12 if op == "call12" else 0
            cargs = {}
            if win in (4, 8):
                max_k = 6 if win == 8 else 4
                for k in range(max_k):
                    rk = win + 2 + k
                    if rk in regs:
                        c = regs[rk]
                        if (ram_lo <= c < ram_hi) or (0 <= c < 64):
                            cargs[2 + k] = c
            calls.append((fn_entry, pc, tgt, cargs))
            ret_val = None
            if tgt in pure_getters and win in (4, 8) and (win + 2) in regs:
                ret_val = pure_getters[tgt](regs[win + 2])
                if ret_val is not None:
                    pure_getter_calls.add((tgt, regs[win + 2], ret_val))
            if win == 8:
                for r in range(10, 16):
                    regs.pop(r, None)
            elif win == 4:
                for r in range(6, 16):
                    regs.pop(r, None)
            elif win == 12:
                for r in range(14, 16):
                    regs.pop(r, None)
            if ret_val is not None and win in (4, 8):
                regs[win + 2] = ret_val
            if tgt not in pure_getters:
                lmem.clear()
            step_ft(regs, stk, lmem, lctx)
            continue
        if op in ("callx4", "callx8", "callx12", "callx0"):
            for r in range(10, 16):
                regs.pop(r, None)
            lmem.clear()
            step_ft(regs, stk, lmem, lctx)
            continue
        if op in ("moveqz", "movnez", "movf", "movt"):
            r, s, tc = args
            if op in ("moveqz", "movnez") and tc in regs:
                take = (regs[tc] == 0) if op == "moveqz" else (regs[tc] != 0)
                if take:
                    if s in regs:
                        regs[r] = regs[s]
                    else:
                        regs.pop(r, None)
                step_ft(regs, stk, lmem, lctx)
            else:
                r_alt = dict(regs)
                if s in regs:
                    r_alt[r] = regs[s]
                else:
                    r_alt.pop(r, None)
                step_ft(regs, stk, lmem, lctx)
                if r_alt != regs:
                    step_ft(r_alt, stk, lmem, lctx)
            continue
        if op in ("rfr", "round.s", "trunc.s", "floor.s", "ceil.s", "utrunc.s"):
            if args:
                regs.pop(args[0], None)
            step_ft(regs, stk, lmem, lctx)
            continue
        if op in _COND_BRANCHES and args:
            ti = idx_by_pc.get(args[-1])
            is_back = ti is not None and ti <= i
            decision = None
            if op in ("beqz", "beqz.n") and args[0] in regs:
                decision = regs[args[0]] == 0
            elif op in ("bnez", "bnez.n") and args[0] in regs:
                decision = regs[args[0]] != 0
            elif op == "bltz" and args[0] in regs:
                decision = sbits(regs[args[0]], 32) < 0
            elif op == "bgez" and args[0] in regs:
                decision = sbits(regs[args[0]], 32) >= 0
            elif op in ("beqi", "bnei", "blti", "bgei", "bltui", "bgeui") and args[0] in regs:
                a, b = regs[args[0]], args[1]
                if op == "beqi":
                    decision = a == (b & 0xFFFFFFFF)
                elif op == "bnei":
                    decision = a != (b & 0xFFFFFFFF)
                elif op == "blti":
                    decision = sbits(a, 32) < b
                elif op == "bgei":
                    decision = sbits(a, 32) >= b
                elif op == "bltui":
                    decision = a < (b & 0xFFFFFFFF)
                elif op == "bgeui":
                    decision = a >= (b & 0xFFFFFFFF)
            elif op in ("bbci", "bbsi") and args[0] in regs:
                bit_set = ((regs[args[0]] >> args[1]) & 1) != 0
                decision = (not bit_set) if op == "bbci" else bit_set
            elif (
                op in ("beq", "bne", "blt", "bge", "bltu", "bgeu", "bnone", "bany", "ball", "bnall")
                and args[0] in regs
                and args[1] in regs
            ):
                a, b = regs[args[0]], regs[args[1]]
                if op == "beq":
                    decision = a == b
                elif op == "bne":
                    decision = a != b
                elif op == "blt":
                    decision = sbits(a, 32) < sbits(b, 32)
                elif op == "bge":
                    decision = sbits(a, 32) >= sbits(b, 32)
                elif op == "bltu":
                    decision = a < b
                elif op == "bgeu":
                    decision = a >= b
                elif op == "bnone":
                    decision = (a & b) == 0
                elif op == "bany":
                    decision = (a & b) != 0
                elif op == "ball":
                    decision = ((~a) & b) == 0
                elif op == "bnall":
                    decision = ((~a) & b) != 0

            if decision is True:
                enqueue(ti, regs, stk, lmem, lctx)
            elif decision is False:
                step_ft(regs, stk, lmem, lctx)
            else:
                step_ft(regs, stk, lmem, lctx)
                if ti is not None and not is_back:
                    enqueue(ti, regs, stk, lmem, lctx)
            continue

        step_ft(regs, stk, lmem, lctx)

    return {
        "stores": stores,
        "loads": loads,
        "calls": calls,
        "mmio_refs": mmio_refs,
        "byte_writes": byte_writes,
        "unresolved_store_pcs": unresolved_store_pcs,
        "used_immutable_bytes": used_immutable_bytes,
        "used_domain_bytes": used_domain_bytes,
        "pure_getter_calls": pure_getter_calls,
        "truncated": truncated,
    }


# ---------------------------------------------------------------------------
# Whole-image byte-mutability classification & negative-proof audit helpers
# ---------------------------------------------------------------------------
def build_smu_dispatch_map(smu, smu_functions):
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
    full_routes = defaultdict(list)
    for fn, rlist in direct_routes.items():
        full_routes[fn].extend(rlist)
        for callee in smu_functions[fn]["calls"]:
            for r in rlist:
                full_routes[callee].append({**r, "hop": 1, "via_handler": fmt_hex(fn)})
    return full_routes


def _scan_unresolved_store_taint(
    body, functions, ram_lo, ram_hi, watch_addrs, window=0x200, skip_store_pcs=None
):
    """Find any computed/indexed store whose base register is tainted by a literal near watch_addrs.

    Preserves accumulated constant struct offsets across `addi`/`addmi` + `addx*`
    so e.g. `0xd0d8 + 0x50 + 4*idx + 4` starts at `0xd12c` (never falsely
    tainting earlier fields like `0xd0e6`). Also skips `(fn_va, pc)` store sites
    proved 100% resolved to concrete addresses by the relational CFG passes.
    """
    watch_set = set(watch_addrs)
    hits_by_target = {a: [] for a in watch_set}
    if not watch_set:
        return hits_by_target
    skip_store_pcs = skip_store_pcs or set()
    min_w = min(watch_set) - window
    max_w = max(watch_set)

    for fn_va, fdata in sorted(functions.items()):
        insns = fdata["instructions"]
        fn_lits = set()
        for _, _, op, args, _ in insns:
            if op == "l32r" and 0 <= args[1] <= len(body) - 4:
                v = u32_at(body, args[1])
                if min_w <= v <= max_w and ram_lo <= v < ram_hi:
                    fn_lits.add(v)
        if not fn_lits:
            continue

        # Fixpoint taint map: reg -> set of (base_lit, const_off, is_indexed)
        taint = {}
        seen_hits = set()
        for _ in range(3):
            for pc, _, op, args, txt in insns:
                if op == "l32r":
                    t, lit = args
                    v = u32_at(body, lit) if 0 <= lit <= len(body) - 4 else None
                    if v in fn_lits:
                        taint[t] = {(v, 0, False)}
                    else:
                        taint.pop(t, None)
                elif op == "mov.n":
                    dst, src = args
                    if src in taint:
                        taint[dst] = set(taint[src])
                    else:
                        taint.pop(dst, None)
                elif op in ("addi", "addi.n", "addmi"):
                    r, s, imm = args
                    if s in taint:
                        taint[r] = {(b, o + imm, idx) for b, o, idx in taint[s]}
                    else:
                        taint.pop(r, None)
                elif op in ("add", "add.n", "addx2", "addx4", "addx8", "sub"):
                    r, s, t = args
                    out = set()
                    if op in ("addx2", "addx4", "addx8"):
                        # Xtensa addxN(r, index=s, base=t) -> N*s + t; base keeps its constant offset
                        if t in taint:
                            for b, o, _ in taint[t]:
                                out.add((b, o, True))
                        if s in taint:
                            for b, _, _ in taint[s]:
                                out.add((b, 0, True))
                    elif op == "sub":
                        if s in taint:
                            for b, _, _ in taint[s]:
                                out.add((b, -window, True))
                    else:
                        if s in taint:
                            for b, o, _ in taint[s]:
                                out.add((b, o, True))
                        if t in taint:
                            for b, o, _ in taint[t]:
                                out.add((b, o, True))
                    if out:
                        taint[r] = out
                    else:
                        taint.pop(r, None)
                elif op in _STORE_WIDTHS:
                    if (fn_va, pc) in skip_store_pcs:
                        continue
                    if op in ("ssx", "ssxp"):
                        _, s, t = args
                        srcs = taint.get(s, set()) | taint.get(t, set())
                        for b, o, _ in srcs:
                            lo_ea = (b + o) & 0xFFFFFFFF
                            for wa in watch_set:
                                if 0 <= wa - lo_ea <= window:
                                    seen_hits.add((wa, fn_va, pc, op, lo_ea, None, txt))
                    else:
                        _, s, off = args
                        if s != 1 and s in taint:
                            eff = 0 if op == "ssip" else off
                            for b, o, is_idx in taint[s]:
                                lo_ea = (b + o + eff) & 0xFFFFFFFF
                                if is_idx:
                                    for wa in watch_set:
                                        if 0 <= wa - lo_ea <= window:
                                            seen_hits.add((wa, fn_va, pc, op, b, o + eff, txt))
                                else:
                                    w = _STORE_WIDTHS[op][0]
                                    for byte_k in range(w):
                                        if (lo_ea + byte_k) in watch_set:
                                            seen_hits.add((lo_ea + byte_k, fn_va, pc, op, b, o + eff, txt))
                elif op in ("l32i", "l32i.n", "l8ui", "l16ui", "l16si", "movi", "movi.n"):
                    if args:
                        taint.pop(args[0], None)
                elif op in ("call4", "call8", "call12"):
                    win = 8 if op == "call8" else 4 if op == "call4" else 12
                    for r in range(win + 2, 16):
                        taint.pop(r, None)

        for wa, fva, pc, op, b, off, txt in sorted(seen_hits):
            hits_by_target[wa].append({
                "function_va": fmt_hex(fva),
                "instruction_va": fmt_hex(pc),
                "opcode": op,
                "tainted_base": fmt_hex(b),
                "store_offset": fmt_hex(off, 2) if off is not None else None,
                "text": txt,
            })
    return hits_by_target


def _scan_uncovered_l32r(body, functions, target_addrs):
    """Check raw bytes outside Ghidra-decoded functions for `l32r` loading any target."""
    covered = bytearray(len(body))
    for fdata in functions.values():
        for pc, sz, _, _, _ in fdata["instructions"]:
            for k in range(sz):
                if pc + k < len(covered):
                    covered[pc + k] = 1
    target_set = set(target_addrs)
    hits = []
    for pc in range(0, len(body) - 3):
        if covered[pc]:
            continue
        if (body[pc] & 0xF) == 1:
            w = body[pc] | (body[pc + 1] << 8) | (body[pc + 2] << 16)
            imm16 = (w >> 8) & 0xFFFF
            lit = (((pc + 3) & ~3) + ((imm16 - 0x10000) << 2)) & 0xFFFFFFFF
            if 0 <= lit <= len(body) - 4:
                val = u32_at(body, lit)
                if val in target_set:
                    hits.append({
                        "pc": fmt_hex(pc),
                        "literal_address": fmt_hex(lit),
                        "value": fmt_hex(val),
                    })
    return hits


def _scan_binary_pointers(body, addr):
    return [fmt_hex(o) for o in range(0, len(body) - 3, 4) if u32_at(body, o) == addr]


# ---------------------------------------------------------------------------
# Multi-pass relational sweep driver (SMU or MP5)
# ---------------------------------------------------------------------------
def _run_component_relational_sweep(
    body,
    functions,
    excluded_infra,
    ram_lo,
    ram_hi,
    target_addrs,
    smn_helpers=None,
    extra_seed_inits=None,
    enable_rom_byte_propagation=True,
    max_hops=2,
):
    """Run two-stage relational concrete-state sweep across one firmware component.

    Stage A (strictly no RAM byte assumptions):
      - Auto-discovers verified pure leaf getters.
      - Runs relational CFG (hop 0..max_hops) with stack-frame slot tracking.
      - Classifies RAM bytes into:
          * `immutable_bytes`: zero static writes anywhere (direct/multi-hop/tainted)
          * `const_byte_domains`: written ONLY by concrete constant byte stores
            (domain size <= 4, including ROM initial value).

    Stage B (only if enable_rom_byte_propagation):
      - Re-runs relational CFG (hop 0..max_hops) allowing `l8ui` to read
        verified immutable descriptor bytes (such as `desc[+2]` slot indices)
        and finite constant-only RAM byte domains (such as `u8[0x9e48] in {1, 3}`).
    """
    pure_getters = find_pure_getters(body, functions)
    target_set = set(target_addrs)

    def _run_passes(immutable_bytes, const_domains):
        stores_by_addr = defaultdict(list)
        loads_by_addr = defaultdict(list)
        func_mmio = defaultdict(set)
        all_byte_writes = defaultdict(set)  # ea -> set of int or None
        all_written_bytes = set()
        hop0_unresolved_stores = set()  # (fn_va, pc)
        hop1_unresolved_stores = set()  # (fn_va, pc)
        hop0_resolved_stores = set()    # (fn_va, pc)
        hop1_resolved_stores = set()    # (fn_va, pc)
        callsites_total = defaultdict(int)
        callsites_with_arg2 = defaultdict(int)
        used_getters = set()
        callee_inits = defaultdict(set)  # tgt -> {(frozenset(cargs), caller_chain, mechanism_tag)}

        if extra_seed_inits:
            for tgt, items in extra_seed_inits.items():
                if tgt in functions and tgt not in excluded_infra:
                    callee_inits[tgt].update(items)

        for fn_va, fdata in sorted(functions.items()):
            if fn_va in excluded_infra:
                continue
            res = analyze_relational(
                body,
                fn_va,
                fdata["instructions"],
                ram_lo,
                ram_hi,
                smn_helpers=smn_helpers,
                pure_getters=pure_getters,
                immutable_ram_bytes=immutable_bytes,
                const_byte_domains=const_domains,
            )
            func_mmio[fn_va].update(res["mmio_refs"])
            used_getters.update(res["pure_getter_calls"])
            for ea, val in res["byte_writes"]:
                all_written_bytes.add(ea)
                all_byte_writes[ea].add(val)
            for upc in res["unresolved_store_pcs"]:
                hop0_unresolved_stores.add((fn_va, upc))
            for _, pc, op, width, fmt, ea in res["stores"]:
                hop0_resolved_stores.add((fn_va, pc))
                if ram_lo <= ea < ram_hi:
                    for b in range(width):
                        all_written_bytes.add(ea + b)
                    if ea in target_set:
                        stores_by_addr[ea].append({
                            "function_va": fmt_hex(fn_va),
                            "instruction_va": fmt_hex(pc),
                            "opcode": op,
                            "store_width_bytes": width,
                            "store_format": fmt,
                            "hop": 0,
                            "via_callers": [],
                            "used_immutable_bytes": sorted(fmt_hex(x) for x in res["used_immutable_bytes"]),
                            "used_domain_bytes": sorted(fmt_hex(x) for x in res["used_domain_bytes"]),
                            "pure_getters_used": sorted(
                                f"{fmt_hex(g)}({fmt_hex(a, 2)})->{fmt_hex(r)}"
                                for g, a, r in res["pure_getter_calls"]
                            ),
                        })
            for _, pc, op, width, fmt, ea in res["loads"]:
                if ea in target_set:
                    loads_by_addr[ea].append((fn_va, pc, op))
            for caller_va, _, tgt, cargs in res["calls"]:
                if tgt in functions and tgt not in excluded_infra:
                    callsites_total[tgt] += 1
                    if 2 in cargs:
                        callsites_with_arg2[tgt] += 1
                    if cargs:
                        callee_inits[tgt].add((frozenset(cargs.items()), (caller_va,), "call"))

        seen_inits = defaultdict(set)
        for hop in range(1, max_hops + 1):
            next_inits = defaultdict(set)
            for tgt, items in sorted(callee_inits.items()):
                if tgt in excluded_infra or tgt not in functions:
                    continue
                for ckey, chain, mech in sorted(items):
                    state_sig = (ckey, chain)
                    if state_sig in seen_inits[tgt]:
                        continue
                    seen_inits[tgt].add(state_sig)
                    res = analyze_relational(
                        body,
                        tgt,
                        functions[tgt]["instructions"],
                        ram_lo,
                        ram_hi,
                        init_state=dict(ckey),
                        smn_helpers=smn_helpers,
                        pure_getters=pure_getters,
                        immutable_ram_bytes=immutable_bytes,
                        const_byte_domains=const_domains,
                    )
                    func_mmio[tgt].update(res["mmio_refs"])
                    used_getters.update(res["pure_getter_calls"])
                    for ea, val in res["byte_writes"]:
                        all_written_bytes.add(ea)
                        all_byte_writes[ea].add(val)
                    for upc in res["unresolved_store_pcs"]:
                        hop1_unresolved_stores.add((tgt, upc))
                    for _, pc, op, width, fmt, ea in res["stores"]:
                        hop1_resolved_stores.add((tgt, pc))
                        if ram_lo <= ea < ram_hi:
                            for b in range(width):
                                all_written_bytes.add(ea + b)
                            if ea in target_set:
                                stores_by_addr[ea].append({
                                    "function_va": fmt_hex(tgt),
                                    "instruction_va": fmt_hex(pc),
                                    "opcode": op,
                                    "store_width_bytes": width,
                                    "store_format": fmt,
                                    "hop": hop,
                                    "seed_kind": mech,
                                    "init_args": {f"a{r}": fmt_hex(v) for r, v in sorted(ckey)},
                                    "via_callers": [fmt_hex(c) for c in chain],
                                    "used_immutable_bytes": sorted(fmt_hex(x) for x in res["used_immutable_bytes"]),
                                    "used_domain_bytes": sorted(fmt_hex(x) for x in res["used_domain_bytes"]),
                                    "pure_getters_used": sorted(
                                        f"{fmt_hex(g)}({fmt_hex(a, 2)})->{fmt_hex(r)}"
                                        for g, a, r in res["pure_getter_calls"]
                                    ),
                                })
                    for _, pc, op, width, fmt, ea in res["loads"]:
                        if ea in target_set:
                            loads_by_addr[ea].append((tgt, pc, op))
                    for _, _, tgt2, cargs2 in res["calls"]:
                        if tgt2 in functions and tgt2 not in excluded_infra and cargs2:
                            next_inits[tgt2].add((frozenset(cargs2.items()), chain + (tgt,), mech))
            callee_inits = next_inits

        # Compute store sites proved 100% concretely resolved (no unknown base executions)
        bin_func_ptrs = set()
        for off in range(0, len(body) - 3, 4):
            v = u32_at(body, off)
            if v in functions:
                bin_func_ptrs.add(v)
        fully_resolved_stores = set()
        for pair in hop0_resolved_stores:
            if pair not in hop0_unresolved_stores:
                fully_resolved_stores.add(pair)
        for pair in hop1_resolved_stores:
            fn_t = pair[0]
            if (
                pair not in hop1_unresolved_stores
                and fn_t not in bin_func_ptrs
                and callsites_total[fn_t] > 0
                and callsites_with_arg2[fn_t] == callsites_total[fn_t]
            ):
                fully_resolved_stores.add(pair)

        return {
            "stores_by_addr": stores_by_addr,
            "loads_by_addr": loads_by_addr,
            "func_mmio": func_mmio,
            "all_written_bytes": all_written_bytes,
            "all_byte_writes": all_byte_writes,
            "fully_resolved_stores": fully_resolved_stores,
            "pure_getters": sorted(pure_getters.keys()),
            "used_getters": used_getters,
        }

    # Stage A: strictly zero RAM byte assumptions
    stage_a = _run_passes(set(), {})
    if not enable_rom_byte_propagation:
        return stage_a, set(), {}

    # Identify candidate RAM bytes actually loaded by l8ui with constant address during Stage A
    # (plus descriptor header bytes of concrete pointers passed to callees).
    candidate_bytes = set()
    for fn_va, fdata in functions.items():
        if fn_va in excluded_infra:
            continue
        # Only gather byte addresses that were actually loaded via l8ui in Stage A
        # or offset +0..+3 of any concrete RAM argument passed to callees
    # Re-collect exact l8ui addresses from Stage A cleanly by doing one fast pass of l8ui targets
    # Actually, compute exact immutable set & constant-only byte domains directly from Stage A:
    written = set(stage_a["all_written_bytes"])
    # Check any byte written ONLY with concrete constant values (no None!)
    const_domains = {}
    for ea, vals in stage_a["all_byte_writes"].items():
        if None not in vals and 0 <= ea < len(body) and len(vals) <= 3:
            dom = set(vals)
            dom.add(body[ea])
            if len(dom) <= 4:
                const_domains[ea] = dom

    # Candidate immutable bytes: RAM bytes in [ram_lo, ram_hi) that had ZERO writes in Stage A.
    # For safety, also exclude any byte that could be reached by an indexed/computed store!
    # We check all candidate descriptor header bytes (offsets +0..+3 of RAM pointers passed as args
    # in Stage A) against _scan_unresolved_store_taint to prove zero hidden indexed writes.
    desc_check_bytes = set()
    for fn_va, fdata in functions.items():
        if fn_va in excluded_infra:
            continue
        res = analyze_relational(
            body, fn_va, fdata["instructions"], ram_lo, ram_hi,
            smn_helpers=smn_helpers, pure_getters=pure_getters,
        )
        for _, _, _, cargs in res["calls"]:
            for val in cargs.values():
                if ram_lo <= val < ram_hi - 4:
                    for off in range(4):
                        desc_check_bytes.add(val + off)
    # Also include +0x40 stride neighbors of descriptor arrays (for 3-element arrays like 0x9e4c/9e8c/9ecc)
    extra_stride = set()
    for b in list(desc_check_bytes):
        if (b & 3) == 0:
            for k in (1, 2):
                cand = b + 0x40 * k
                if ram_lo <= cand < ram_hi - 4:
                    for off in range(4):
                        extra_stride.add(cand + off)
    desc_check_bytes.update(extra_stride)

    taint_on_desc = _scan_unresolved_store_taint(
        body,
        functions,
        ram_lo,
        ram_hi,
        desc_check_bytes,
        window=0x40,
        skip_store_pcs=stage_a["fully_resolved_stores"],
    )
    # Exclude from immutable_bytes any byte written directly OR hit by a genuinely unresolved tainted store
    tainted_written = {ea for ea, hits in taint_on_desc.items() if hits}
    immutable_bytes = {
        ea for ea in desc_check_bytes
        if ea not in written and ea not in tainted_written and 0 <= ea < len(body)
    }

    # Stage B: re-run with verified immutable descriptor bytes & finite constant-only byte domains
    stage_b = _run_passes(immutable_bytes, const_domains)

    # Re-check descriptor bytes once const_byte_domains resolved domain-bounded loops (e.g., 0x3d74c)
    taint_on_desc_b = _scan_unresolved_store_taint(
        body,
        functions,
        ram_lo,
        ram_hi,
        desc_check_bytes,
        window=0x40,
        skip_store_pcs=stage_b["fully_resolved_stores"],
    )
    tainted_written_b = {ea for ea, hits in taint_on_desc_b.items() if hits}
    immutable_bytes_b = {
        ea for ea in desc_check_bytes
        if ea not in stage_b["all_written_bytes"] and ea not in tainted_written_b and 0 <= ea < len(body)
    }
    if immutable_bytes_b != immutable_bytes:
        immutable_bytes = immutable_bytes_b
        stage_b = _run_passes(immutable_bytes, const_domains)
        newly_written_imm = immutable_bytes & stage_b["all_written_bytes"]
        if newly_written_imm:
            immutable_bytes -= newly_written_imm
            stage_b = _run_passes(immutable_bytes, const_domains)

    return stage_b, immutable_bytes, const_domains


# ---------------------------------------------------------------------------
# MP5 IRQ Table Extractor (0x0000e650..0x0000e6ec)
# ---------------------------------------------------------------------------
def extract_mp5_irq_seeds(mp5, mp5_functions):
    """Extract verified (handler_va, irq_id) seeds from MP5 IRQ table 0x0000e650."""
    seeds = defaultdict(set)
    entries = []
    for k in range(MP5_IRQ_CORE_COUNT):
        off = MP5_IRQ_TABLE_VA + k * MP5_IRQ_ENTRY_SIZE
        if off + MP5_IRQ_ENTRY_SIZE > len(mp5):
            break
        w0, w1, w2, w3, handler = struct.unpack_from("<5I", mp5, off)
        if handler in mp5_functions:
            irq_id = (w0 >> 16) & 0x7F
            seeds[handler].add((frozenset(((2, irq_id),)), (off,), "mp5_irq_table"))
            entries.append({
                "table_entry_va": fmt_hex(off),
                "word0": fmt_hex(w0),
                "irq_id": fmt_hex(irq_id, 2),
                "handler_va": fmt_hex(handler),
            })
    return seeds, entries


# ---------------------------------------------------------------------------
# Main Resolution Engine
# ---------------------------------------------------------------------------
def _dedup_producers(raw_list, func_mmio, dispatch_map=None):
    seen = set()
    out = []
    mmio_all = set()
    dispatch_map = dispatch_map or {}
    for rec in sorted(
        raw_list,
        key=lambda r: (
            r["function_va"],
            r["instruction_va"],
            r["opcode"],
            r["hop"],
            tuple(r.get("via_callers", [])),
            tuple(sorted(r.get("init_args", {}).items())),
        ),
    ):
        key = (
            rec["function_va"],
            rec["instruction_va"],
            rec["opcode"],
            rec["hop"],
            tuple(rec.get("via_callers", [])),
            tuple(sorted(rec.get("init_args", {}).items())),
        )
        if key in seen:
            continue
        seen.add(key)
        fva = int(rec["function_va"], 16)
        fmmio = set(func_mmio.get(fva, set()))
        droutes = list(dispatch_map.get(fva, []))
        for c_hex in rec.get("via_callers", []):
            cva = int(c_hex, 16)
            fmmio.update(func_mmio.get(cva, set()))
            for dr in dispatch_map.get(cva, []):
                if dr not in droutes:
                    droutes.append(dr)
        mmio_all.update(fmmio)
        item = dict(rec)
        item["mmio_addresses"] = [fmt_hex(x) for x in sorted(fmmio)]
        if droutes:
            item["dispatch_routes"] = droutes[:8]
        out.append(item)
    return out, sorted(fmt_hex(x) for x in mmio_all)


def run_opaque17_analysis(
    sweep_json_path,
    smu_bin_path=None,
    mp5_bin_path=None,
    smu_study_path=None,
    mp5_study_path=None,
    allow_synthetic=False,
):
    sweep_raw = sweep_json_path.read_bytes()
    sweep_sha = sha256_hex(sweep_raw)
    sweep = json.loads(sweep_raw.decode("utf-8"))

    # Verify baseline sweep honesty invariants
    if sweep.get("schema") != "octool.r9.granite.pm241.sweep.v1":
        raise ValueError(f"Unexpected sweep JSON schema: {sweep.get('schema')}")
    for inv in ("same_boot_verified", "mp5_commit_verified", "physical_unit_verified", "runtime_write_enabled"):
        if sweep.get(inv) is not False:
            raise ValueError(f"Sweep JSON invariant violated: {inv}={sweep.get(inv)}")

    opaque_unnamed = [
        w for w in sweep["words"]
        if w["baseline_status"] == "unnamed_r9_target" and w["evidence_grade"] != "verified_producer"
    ]
    opaque_baseline = [
        w for w in sweep["words"]
        if w["baseline_status"] != "unnamed_r9_target" and w["evidence_grade"] != "verified_producer"
    ]
    opaque_mp5_core = [
        r for r in sweep["mp5_array_cross_check"]["core_rows"]
        if r["evidence_grade"] != "verified_producer"
    ]
    opaque_mp5_target = [
        r for r in sweep["mp5_array_cross_check"]["target_rows"]
        if r["evidence_grade"] != "verified_producer"
    ]

    # Mode 1: sweep-JSON-only inventory when raw firmware binaries are not supplied
    if smu_bin_path is None or mp5_bin_path is None:
        return _build_inventory_only_report(
            sweep,
            sweep_sha,
            opaque_unnamed,
            opaque_baseline,
            opaque_mp5_core,
            opaque_mp5_target,
        )

    # Auto-locate Ghidra study JSONs alongside sweep JSON if omitted
    sweep_dir = sweep_json_path.resolve().parent
    if smu_study_path is None:
        smu_study_path = sweep_dir / "smu" / "smu-study.json"
    if mp5_study_path is None:
        mp5_study_path = sweep_dir / "mp5" / "smu-study.json"

    smu = smu_bin_path.read_bytes()
    mp5 = mp5_bin_path.read_bytes()
    smu_expected = None if allow_synthetic else SMU_SHA
    mp5_expected = None if allow_synthetic else MP5_SHA
    smu_functions, smu_meta = load_verified_study(smu_study_path, smu, smu_expected)
    mp5_functions, mp5_meta = load_verified_study(mp5_study_path, mp5, mp5_expected)

    if not allow_synthetic:
        assert not smu_meta["function_selection_truncated"], "SMU function selection truncated"
        assert not mp5_meta["function_selection_truncated"], "MP5 function selection truncated"

    smu_ram_lo, smu_ram_hi = (0x1000, len(smu)) if allow_synthetic else (0x6000, 0x18000)
    mp5_ram_lo, mp5_ram_hi = (0x1000, len(mp5)) if allow_synthetic else (0x6000, 0x20000)

    smu_target_addrs = sorted({
        int(w["source_smu_address"], 16)
        for w in (opaque_unnamed + opaque_baseline)
        if w.get("source_smu_address")
    })
    mp5_target_addrs = sorted({
        int(r["slot0_mp5_address"], 16) for r in opaque_mp5_core if r.get("slot0_mp5_address")
    } | {
        int(r["mp5_address"], 16) for r in opaque_mp5_target if r.get("mp5_address")
    })

    # Run enhanced SMU relational sweep (stack frame + immutable ROM descriptor bytes + 2-hop)
    smu_res, smu_immutable_bytes, smu_const_domains = _run_component_relational_sweep(
        smu,
        smu_functions,
        SMU_EXCLUDED_INFRA,
        smu_ram_lo,
        smu_ram_hi,
        smu_target_addrs,
        smn_helpers=SMU_SMN_HELPER_ARG_REG,
        enable_rom_byte_propagation=True,
        max_hops=2,
    )
    smu_dispatch = build_smu_dispatch_map(smu, smu_functions)

    # Run enhanced MP5 relational sweep (auto pure-getter eval + IRQ table + 2-hop)
    mp5_irq_seeds, mp5_irq_entries = extract_mp5_irq_seeds(mp5, mp5_functions)
    mp5_res, _, _ = _run_component_relational_sweep(
        mp5,
        mp5_functions,
        MP5_EXCLUDED_INFRA,
        mp5_ram_lo,
        mp5_ram_hi,
        mp5_target_addrs,
        extra_seed_inits=mp5_irq_seeds,
        enable_rom_byte_propagation=False,
        max_hops=2,
    )

    # Negative-proof audit over all SMU targets that STILL have zero producers
    unresolved_smu_addrs = [
        a for a in smu_target_addrs if not smu_res["stores_by_addr"].get(a)
    ]
    taint_audit = _scan_unresolved_store_taint(
        smu,
        smu_functions,
        smu_ram_lo,
        smu_ram_hi,
        unresolved_smu_addrs,
        window=0x200,
        skip_store_pcs=smu_res["fully_resolved_stores"],
    )
    uncovered_l32r = _scan_uncovered_l32r(smu, smu_functions, unresolved_smu_addrs)
    uncovered_by_val = defaultdict(list)
    for h in uncovered_l32r:
        uncovered_by_val[int(h["value"], 16)].append(h)

    def _grade_smu_word(w):
        src_hex = w.get("source_smu_address")
        src_addr = int(src_hex, 16) if src_hex else None
        raw_prods = smu_res["stores_by_addr"].get(src_addr, []) if src_addr is not None else []
        prods, mmio = _dedup_producers(raw_prods, smu_res["func_mmio"], smu_dispatch)
        resolved = len(prods) > 0

        # Classify resolution technique honestly
        resolution_category = None
        if resolved:
            if any(p.get("used_immutable_bytes") for p in prods):
                resolution_category = "immutable_rom_descriptor_indexed_store"
            elif any(p.get("hop", 0) >= 2 for p in prods):
                resolution_category = "multihop_constant_arg_propagation"
            elif any(p.get("hop", 0) == 0 for p in prods):
                resolution_category = "stack_frame_spilled_loop_tracking"
            else:
                resolution_category = "relational_cfg_propagation"
            opaque_classification = None
            neg_audit = None
        else:
            init_u32 = int(w["source_image_initial_u32"], 16) if w.get("source_image_initial_u32") else 0
            bin_ptrs = _scan_binary_pointers(smu, src_addr) if src_addr is not None else []
            taint_hits = taint_audit.get(src_addr, []) if src_addr is not None else []
            uncov_hits = uncovered_by_val.get(src_addr, []) if src_addr is not None else []
            # Check whether any bad_instruction_truncation function references near src_addr
            trunc_near = []
            for fva in smu_meta["bad_instruction_truncation_functions"]:
                for pc, _, op, args, _ in smu_functions[fva]["instructions"]:
                    if op == "l32r" and 0 <= args[1] <= len(smu) - 4:
                        v = u32_at(smu, args[1])
                        if src_addr is not None and 0 <= src_addr - v <= 0x200:
                            trunc_near.append({"function_va": fmt_hex(fva), "pc": fmt_hex(pc), "literal": fmt_hex(v)})
            neg_audit = {
                "relational_stores_found": 0,
                "tainted_indexed_stores_in_window": taint_hits,
                "truncated_function_near_refs": trunc_near,
                "uncovered_code_l32r_exact_refs": uncov_hits,
                "binary_32bit_pointer_locations": bin_ptrs,
                "smu_readers_from_sweep": [
                    c for c in w.get("consumer_and_formatter_xrefs", [])
                    if c.get("role") == "smu_reader"
                ],
            }
            if init_u32 != 0 and len(taint_hits) == 0 and len(uncov_hits) == 0:
                opaque_classification = "verified_rom_threshold_no_static_writer"
            elif init_u32 != 0:
                opaque_classification = "image_initialized_no_static_store_resolved"
            else:
                opaque_classification = "runtime_bounded_or_no_static_store_resolved"

        # Check runtime activation condition honesty notes (e.g., domain byte dependency)
        domain_deps = {}
        for p in prods:
            for db_hex in p.get("used_domain_bytes", []):
                dba = int(db_hex, 16)
                if dba in smu_const_domains:
                    domain_deps[db_hex] = {
                        "initial_rom_byte": smu[dba],
                        "static_reachable_values": sorted(smu_const_domains[dba]),
                    }

        return {
            "index": w["index"],
            "byte_offset": w["byte_offset"],
            "output_ram_address": w["output_ram_address"],
            "baseline_status": w["baseline_status"],
            "baseline_group": w["baseline_group"],
            "baseline_label": w["baseline_label"],
            "baseline_unit": w["baseline_unit"],
            "physical_unit_verified": False,
            "export_mechanism": w["export_mechanism"],
            "source_smu_address": src_hex,
            "source_image_initial_u32": w["source_image_initial_u32"],
            "source_image_initial_f32": w["source_image_initial_f32"],
            "r9_evidence_grade": w["evidence_grade"],
            "r10_evidence_grade": "verified_producer" if resolved else "unreferenced_or_opaque",
            "newly_resolved": resolved,
            "resolution_category": resolution_category,
            "opaque_classification": opaque_classification,
            "producer_functions": prods,
            "source_mmio_or_registers": mmio,
            "runtime_byte_domain_dependencies": domain_deps,
            "negative_proof_audit": neg_audit,
        }

    unnamed_results = [_grade_smu_word(w) for w in opaque_unnamed]
    baseline_results = [_grade_smu_word(w) for w in opaque_baseline]

    def _grade_mp5_row(r, kind):
        addr_hex = r["slot0_mp5_address"] if kind == "core" else r["mp5_address"]
        addr = int(addr_hex, 16)
        raw_prods = mp5_res["stores_by_addr"].get(addr, [])
        prods, mmio = _dedup_producers(raw_prods, mp5_res["func_mmio"])
        resolved = len(prods) > 0
        cat = None
        if resolved:
            if any(p.get("seed_kind") == "mp5_irq_table" for p in prods):
                cat = "mp5_irq_table_and_pure_getter_core_index"
            elif any(p.get("pure_getters_used") for p in prods):
                cat = "pure_base_getter_and_addmi_offset"
            else:
                cat = "relational_cfg_propagation"
        return {
            "row_kind": kind,
            "row": r["row"],
            "baseline_status": r["baseline_status"],
            "baseline_label": r["baseline_label"],
            "baseline_unit": r["baseline_unit"],
            "physical_unit_verified": False,
            "mp5_address": addr_hex,
            "r9_evidence_grade": r["evidence_grade"],
            "r10_evidence_grade": "verified_producer" if resolved else "unreferenced_or_opaque",
            "newly_resolved": resolved,
            "resolution_category": cat,
            "producer_functions": prods,
            "source_mmio_or_registers": mmio,
        }

    mp5_core_results = [_grade_mp5_row(r, "core") for r in opaque_mp5_core]
    mp5_target_results = [_grade_mp5_row(r, "target") for r in opaque_mp5_target]

    new_unnamed = sum(1 for x in unnamed_results if x["newly_resolved"])
    rem_unnamed = len(unnamed_results) - new_unnamed
    new_baseline = sum(1 for x in baseline_results if x["newly_resolved"])
    rem_baseline = len(baseline_results) - new_baseline
    new_mp5_core = sum(1 for x in mp5_core_results if x["newly_resolved"])
    new_mp5_target = sum(1 for x in mp5_target_results if x["newly_resolved"])

    r9_sum = sweep["summary"]
    r9_all_verified = r9_sum["evidence_grade_counts_all_301"]["verified_producer"]
    r9_unnamed_verified = r9_sum["evidence_grade_counts_unnamed_241"]["verified_producer"]
    r9_mp5_core_verified = sum(
        1 for r in sweep["mp5_array_cross_check"]["core_rows"]
        if r["evidence_grade"] == "verified_producer"
    )
    r9_mp5_target_verified = sum(
        1 for r in sweep["mp5_array_cross_check"]["target_rows"]
        if r["evidence_grade"] == "verified_producer"
    )

    report = {
        "schema": "octool.r10.granite.opaque17.v1",
        "schema_version": 1,
        "mode": "full_firmware_byte_checked",
        "raw_firmware_binaries_provided": True,
        "platform": sweep["platform"],
        "bios": sweep["bios"],
        "firmware_version": sweep["firmware_version"],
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
            "sweep_json_sha256": sweep_sha,
            "smu": smu_meta,
            "mp5": mp5_meta,
            "mp5_irq_table_0xe650_entries": mp5_irq_entries,
            "smu_verified_immutable_descriptor_bytes_count": len(smu_immutable_bytes),
            "smu_finite_constant_byte_domains_count": len(smu_const_domains),
            "mp5_auto_verified_pure_getters": [fmt_hex(x) for x in mp5_res["pure_getters"]],
        },
        "summary": {
            "r9_opaque_unnamed_target_count": len(unnamed_results),
            "newly_resolved_unnamed_17": new_unnamed,
            "remaining_opaque_unnamed_17": rem_unnamed,
            "unnamed_241_verified_before": r9_unnamed_verified,
            "unnamed_241_verified_after": r9_unnamed_verified + new_unnamed,
            "unnamed_241_total": r9_sum["unnamed_target_words"],
            "r9_opaque_baseline_count": len(baseline_results),
            "newly_resolved_baseline_8": new_baseline,
            "remaining_opaque_baseline_8": rem_baseline,
            "all_301_verified_before": r9_all_verified,
            "all_301_verified_after": r9_all_verified + new_unnamed + new_baseline,
            "all_301_total": r9_sum["total_common_words"],
            "r9_opaque_mp5_count": len(mp5_core_results) + len(mp5_target_results),
            "newly_resolved_mp5_2": new_mp5_core + new_mp5_target,
            "remaining_opaque_mp5_2": (len(mp5_core_results) - new_mp5_core) + (len(mp5_target_results) - new_mp5_target),
            "mp5_core_18_verified_before": r9_mp5_core_verified,
            "mp5_core_18_verified_after": r9_mp5_core_verified + new_mp5_core,
            "mp5_target_12_verified_before": r9_mp5_target_verified,
            "mp5_target_12_verified_after": r9_mp5_target_verified + new_mp5_target,
        },
        "opaque_unnamed_17_results": unnamed_results,
        "opaque_mp5_2_results": {
            "core_rows": mp5_core_results,
            "target_rows": mp5_target_results,
        },
        "opaque_baseline_8_audit": baseline_results,
        "limitations": [
            "Static Xtensa LE relational CFG analysis only; no firmware execution, peripheral emulation, or live hardware access.",
            "Producer VAs, immutable descriptor indices, and MMIO registers never prove physical units, board rails, freshness, same-boot pairing, or MP5 commit.",
            "Unwritten image-initialized threshold constants (words 209, 211, 213, 215, 265, 266) and runtime-bounded DPM dom0 states 2..3 (words 73, 74, 78, 81, 82, 85, 86) remain strictly unreferenced_or_opaque.",
        ],
    }

    _assert_report_invariants(report)
    return report


def _build_inventory_only_report(
    sweep, sweep_sha, opaque_unnamed, opaque_baseline, opaque_mp5_core, opaque_mp5_target
):
    """Honest fallback when `--sweep-json` is passed without raw firmware binaries."""
    r9_sum = sweep["summary"]
    r9_all_v = r9_sum["evidence_grade_counts_all_301"]["verified_producer"]
    r9_un_v = r9_sum["evidence_grade_counts_unnamed_241"]["verified_producer"]
    r9_mc_v = sum(
        1 for r in sweep["mp5_array_cross_check"]["core_rows"]
        if r["evidence_grade"] == "verified_producer"
    )
    r9_mt_v = sum(
        1 for r in sweep["mp5_array_cross_check"]["target_rows"]
        if r["evidence_grade"] == "verified_producer"
    )

    def _inv_smu(w):
        return {
            "index": w["index"],
            "byte_offset": w["byte_offset"],
            "output_ram_address": w["output_ram_address"],
            "baseline_status": w["baseline_status"],
            "baseline_group": w["baseline_group"],
            "baseline_label": w["baseline_label"],
            "baseline_unit": w["baseline_unit"],
            "physical_unit_verified": False,
            "export_mechanism": w["export_mechanism"],
            "source_smu_address": w["source_smu_address"],
            "source_image_initial_u32": w["source_image_initial_u32"],
            "source_image_initial_f32": w["source_image_initial_f32"],
            "r9_evidence_grade": w["evidence_grade"],
            "r10_evidence_grade": w["evidence_grade"],
            "newly_resolved": False,
            "resolution_category": None,
            "opaque_classification": "raw_firmware_binaries_not_supplied",
            "producer_functions": [],
            "source_mmio_or_registers": [],
            "runtime_byte_domain_dependencies": {},
            "negative_proof_audit": None,
        }

    def _inv_mp5(r, kind):
        return {
            "row_kind": kind,
            "row": r["row"],
            "baseline_status": r["baseline_status"],
            "baseline_label": r["baseline_label"],
            "baseline_unit": r["baseline_unit"],
            "physical_unit_verified": False,
            "mp5_address": r["slot0_mp5_address"] if kind == "core" else r["mp5_address"],
            "r9_evidence_grade": r["evidence_grade"],
            "r10_evidence_grade": r["evidence_grade"],
            "newly_resolved": False,
            "resolution_category": None,
            "producer_functions": [],
            "source_mmio_or_registers": [],
        }

    report = {
        "schema": "octool.r10.granite.opaque17.v1",
        "schema_version": 1,
        "mode": "sweep_json_inventory_only",
        "raw_firmware_binaries_provided": False,
        "platform": sweep["platform"],
        "bios": sweep["bios"],
        "firmware_version": sweep["firmware_version"],
        "synthetic_test_input": bool(sweep.get("synthetic_test_input", False)),
        "hardware_execution": False,
        "hardware_accessed": False,
        "same_boot_verified": False,
        "mp5_commit_verified": False,
        "physical_core_binding_verified": False,
        "physical_unit_verified": False,
        "runtime_write_enabled": False,
        "new_physical_units": {},
        "sources": {
            "sweep_json_sha256": sweep_sha,
            "note": "Pass --smu-bin and --mp5-bin to execute byte-checked Xtensa LE resolution.",
        },
        "summary": {
            "r9_opaque_unnamed_target_count": len(opaque_unnamed),
            "newly_resolved_unnamed_17": 0,
            "remaining_opaque_unnamed_17": len(opaque_unnamed),
            "unnamed_241_verified_before": r9_un_v,
            "unnamed_241_verified_after": r9_un_v,
            "unnamed_241_total": r9_sum["unnamed_target_words"],
            "r9_opaque_baseline_count": len(opaque_baseline),
            "newly_resolved_baseline_8": 0,
            "remaining_opaque_baseline_8": len(opaque_baseline),
            "all_301_verified_before": r9_all_v,
            "all_301_verified_after": r9_all_v,
            "all_301_total": r9_sum["total_common_words"],
            "r9_opaque_mp5_count": len(opaque_mp5_core) + len(opaque_mp5_target),
            "newly_resolved_mp5_2": 0,
            "remaining_opaque_mp5_2": len(opaque_mp5_core) + len(opaque_mp5_target),
            "mp5_core_18_verified_before": r9_mc_v,
            "mp5_core_18_verified_after": r9_mc_v,
            "mp5_target_12_verified_before": r9_mt_v,
            "mp5_target_12_verified_after": r9_mt_v,
        },
        "opaque_unnamed_17_results": [_inv_smu(w) for w in opaque_unnamed],
        "opaque_mp5_2_results": {
            "core_rows": [_inv_mp5(r, "core") for r in opaque_mp5_core],
            "target_rows": [_inv_mp5(r, "target") for r in opaque_mp5_target],
        },
        "opaque_baseline_8_audit": [_inv_smu(w) for w in opaque_baseline],
        "limitations": [
            "Sweep-JSON-only inventory mode: raw smu-62-54-body.bin / mp5-62-54-body.bin were not supplied, so zero firmware resolutions were fabricated.",
        ],
    }
    _assert_report_invariants(report)
    return report


def _assert_report_invariants(report):
    assert report["hardware_execution"] is False
    assert report["hardware_accessed"] is False
    assert report["same_boot_verified"] is False
    assert report["mp5_commit_verified"] is False
    assert report["physical_core_binding_verified"] is False
    assert report["physical_unit_verified"] is False
    assert report["runtime_write_enabled"] is False
    assert report["new_physical_units"] == {}
    for w in report["opaque_unnamed_17_results"]:
        assert w["physical_unit_verified"] is False
        assert w["baseline_unit"] == "unverified"
        assert w["r10_evidence_grade"] in ("verified_producer", "unreferenced_or_opaque")
    for w in report["opaque_baseline_8_audit"]:
        assert w["physical_unit_verified"] is False
        assert w["r10_evidence_grade"] in ("verified_producer", "unreferenced_or_opaque")
    for r in report["opaque_mp5_2_results"]["core_rows"] + report["opaque_mp5_2_results"]["target_rows"]:
        assert r["physical_unit_verified"] is False
        assert r["r10_evidence_grade"] in ("verified_producer", "unreferenced_or_opaque")


# ---------------------------------------------------------------------------
# Synthetic Xtensa LE encoders & comprehensive self-test (--selftest)
# ---------------------------------------------------------------------------
def _u24(w):
    return bytes((w & 0xFF, (w >> 8) & 0xFF, (w >> 16) & 0xFF))


def _u16(w):
    return bytes((w & 0xFF, (w >> 8) & 0xFF))


def _enc_entry(sp_reg, frame_bytes):
    return _u24((((frame_bytes // 8) & 0xFFF) << 12) | ((sp_reg & 0xF) << 8) | 0x36)


def _enc_l32r(t, pc, lit_addr):
    delta = (lit_addr - ((pc + 3) & ~3)) >> 2
    assert -65536 <= delta < 0
    return _u24(((delta & 0xFFFF) << 8) | ((t & 0xF) << 4) | 0x1)


def _enc_movi_n(s, val):
    assert -32 <= val <= 95
    imm7 = val + 128 if val < 0 else val
    return _u16(((imm7 & 0xF) << 12) | ((s & 0xF) << 8) | (((imm7 >> 4) & 7) << 4) | 0xC)


def _enc_movi(t, val):
    assert -2048 <= val <= 2047
    u = val & 0xFFF
    return _u24(((u & 0xFF) << 16) | (10 << 12) | (((u >> 8) & 0xF) << 8) | ((t & 0xF) << 4) | 0x2)


def _enc_mov_n(t, s):
    return _u16((0 << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0xD)


def _enc_addi(t, s, imm):
    assert -128 <= imm <= 127
    return _u24(((imm & 0xFF) << 16) | (12 << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0x2)


def _enc_addi_n(r, s, imm):
    assert imm == -1 or (1 <= imm <= 15)
    t = 0 if imm == -1 else imm
    return _u16(((r & 0xF) << 12) | ((s & 0xF) << 8) | (t << 4) | 0xB)


def _enc_addmi(t, s, imm):
    assert imm % 256 == 0 and -32768 <= imm <= 32512
    return _u24((((imm // 256) & 0xFF) << 16) | (13 << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0x2)


def _enc_add_n(r, s, t):
    return _u16(((r & 0xF) << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0xA)


def _enc_addx4(r, s, t):
    return _u24((10 << 20) | (0 << 16) | ((r & 0xF) << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0x0)


def _enc_mull(r, s, t):
    return _u24((8 << 20) | (2 << 16) | ((r & 0xF) << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0x0)


def _enc_quos(r, s, t):
    return _u24((13 << 20) | (2 << 16) | ((r & 0xF) << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0x0)


def _enc_mul16s(r, s, t):
    return _u24((13 << 20) | (1 << 16) | ((r & 0xF) << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0x0)


def _enc_extui(r, t, sh, width):
    assert 0 <= sh <= 31 and 1 <= width <= 16
    op1 = 4 | ((sh >> 4) & 1)
    return _u24(((width - 1) << 20) | (op1 << 16) | ((r & 0xF) << 12) | ((sh & 0xF) << 8) | ((t & 0xF) << 4) | 0x0)


def _enc_moveqz(r, s, t):
    return _u24((8 << 20) | (3 << 16) | ((r & 0xF) << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0x0)


def _enc_l32i_n(t, s, off):
    assert off % 4 == 0 and 0 <= off <= 60
    return _u16(((off // 4) << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0x8)


def _enc_s32i_n(t, s, off):
    assert off % 4 == 0 and 0 <= off <= 60
    return _u16(((off // 4) << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0x9)


def _enc_l8ui(t, s, off):
    assert 0 <= off <= 255
    return _u24((off << 16) | (0 << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0x2)


def _enc_s8i(t, s, off):
    assert 0 <= off <= 255
    return _u24((off << 16) | (4 << 12) | ((s & 0xF) << 8) | ((t & 0xF) << 4) | 0x2)


def _enc_ssi(ft, s, off):
    assert off % 4 == 0 and 0 <= off <= 1020
    return _u24(((off // 4) << 16) | (4 << 12) | ((s & 0xF) << 8) | ((ft & 0xF) << 4) | 0x3)


def _enc_bnez(s, pc, target):
    off = target - (pc + 4)
    assert -2048 <= off <= 2047
    return _u24(((off & 0xFFF) << 12) | ((s & 0xF) << 8) | (1 << 6) | (1 << 4) | 0x6)


def _enc_bbci(s, bit, pc, target):
    off = target - (pc + 4)
    assert -128 <= off <= 127 and 0 <= bit <= 31
    r = 6 | ((bit >> 4) & 1)
    return _u24(((off & 0xFF) << 16) | (r << 12) | ((s & 0xF) << 8) | ((bit & 0xF) << 4) | 0x7)


def _enc_call8(pc, target):
    off = ((target - ((pc & ~3) + 4)) >> 2) & 0x3FFFF
    return _u24((off << 6) | (2 << 4) | 0x5)


def _enc_memw():
    return _u24((0 << 20) | (0 << 16) | (2 << 12) | (0 << 8) | (12 << 4) | 0x0)


def _enc_retw_n():
    return _u16(0xF01D)


def run_selftest():
    """Verify exact Xtensa decoding, stack-frame loops, ROM descriptors, MP5 getters, and mutation guards."""
    # 1. Verify QUOS vs MUL16S opcode separation and MEMW decoding (exact Xtensa ISA!)
    assert decode_xtensa_bytes(_enc_quos(2, 2, 3), 0x2E61F) == (3, "quos", (2, 2, 3))
    assert decode_xtensa_bytes(_enc_mul16s(2, 2, 3), 0x2E61F) == (3, "mul16s", (2, 2, 3))
    assert decode_xtensa_bytes(_enc_memw(), 0x2A0E0) == (3, "memw", ())
    assert decode_xtensa_bytes(_enc_addmi(3, 3, 0x800), 0x25D8A) == (3, "addmi", (3, 3, 0x800))
    assert decode_xtensa_bytes(_enc_bbci(3, 0, 0x37317, 0x37337), 0x37317) == (3, "bbci", (3, 0, 0x37337))
    assert decode_xtensa_bytes(_enc_movi_n(9, -1), 0x20000) == (2, "movi.n", (9, -1))

    smu = bytearray(0x40000)
    mp5 = bytearray(0x40000)

    # SMU synthetic layout:
    # - 0x0000c704..0x0000c720: DPM dom1 2x4 policy words written by 4-trip stack-spilled loop 0x20000
    # - 0x0000d0e4: immutable ROM descriptor (mode=2, b1=0, slot=3, flags=3) -> 0x8c30+0x14+3*4 = 0x8c50 (word 41)
    # - 0x0000d104: mutable descriptor (slot byte overwritten with unknown value!) -> 0x8c54 (word 42 MUST NOT resolve!)
    # - 0x0000af54: image-initialized 90.0f ROM threshold (word 209, never written -> MUST stay opaque!)
    # - 0x00009700..0x00009704: 2-trip stack-spilled loop (word 213 at 0x9708 MUST NOT be over-widened!)
    smu[0xD0E4:0xD0E8] = bytes((2, 0, 3, 3))
    smu[0xD104:0xD108] = bytes((2, 0, 4, 3))
    struct.pack_into("<I", smu, 0x8C50, 0x3FC28F5C)
    struct.pack_into("<I", smu, 0x8C54, 0x3FC28F5C)
    struct.pack_into("<I", smu, 0xAF54, 0x42B40000)  # 90.0f
    struct.pack_into("<I", smu, 0x9708, 0x414CCCCD)  # 12.8f

    # SMU literals at 0x11000..0x11020
    for addr, val in {
        0x11000: 0x0000C6E4,  # DPM dom1 base
        0x11004: 0x00008C30,  # 1.52f array base
        0x11008: 0x0000D0E4,  # immutable descriptor
        0x1100C: 0x0000D104,  # mutable descriptor (negative test)
        0x11010: 0x00009700,  # 2-trip loop base (over-widening guard)
        0x11014: 0x0000AF54,  # ROM threshold (read-only)
    }.items():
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

    # SMU 0x20000: stack-spilled 4-trip countdown loop writing 0xc710..0xc704 (+0x20) and 0xc720..0xc714 (+0x30)
    f_sp_loop = emit_func(smu, 0x20000, [
        (_enc_entry(1, 0x30), "entry a1,0x30"),
        (_enc_l32r(7, 0x20003, 0x11000), "l32r a7,0x00011000"),
        (_enc_movi_n(9, 4), "movi.n a9,0x4"),
        (_enc_s32i_n(9, 1, 4), "s32i.n a9,a1,0x4"),
        (_enc_addi_n(3, 7, 12), "addi.n a3,a7,0xc"),
        # loop body @ 0x2000c
        (_enc_ssi(0, 3, 0x20), "ssi f0,a3,0x20"),
        (_enc_ssi(0, 3, 0x30), "ssi f0,a3,0x30"),
        (_enc_addi(3, 3, -4), "addi a3,a3,-0x4"),
        (_enc_l32i_n(11, 1, 4), "l32i.n a11,a1,0x4"),
        (_enc_addi_n(11, 11, -1), "addi.n a11,a11,-0x1"),
        (_enc_s32i_n(11, 1, 4), "s32i.n a11,a1,0x4"),
        (_enc_bnez(11, 0x2001B, 0x2000C), "bnez a11,0x0002000c"),
        (_enc_retw_n(), "retw.n"),
    ])

    # SMU 0x20100: descriptor-indexed helper (like 0x37194/0x37308): if (a2[3] & 1) write 0x8c30 + a2[2]*4 + 0x14
    f_desc_writer = emit_func(smu, 0x20100, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_l8ui(4, 2, 3), "l8ui a4,a2,0x3"),
        (_enc_bbci(4, 0, 0x20106, 0x20118), "bbci a4,0x0,0x00020118"),
        (_enc_l32r(8, 0x20109, 0x11004), "l32r a8,0x00011004"),
        (_enc_l8ui(5, 2, 2), "l8ui a5,a2,0x2"),
        (_enc_addx4(5, 5, 8), "addx4 a5,a5,a8"),
        (_enc_ssi(0, 5, 0x14), "ssi f0,a5,0x14"),
        (_enc_retw_n(), "retw.n"),
    ])

    # SMU 0x20140: caller calling f_desc_writer on immutable 0xd0e4 AND mutable 0xd104 (corrupted with unknown a2!)
    f_desc_caller = emit_func(smu, 0x20140, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_l32r(10, 0x20143, 0x11008), "l32r a10,0x00011008"),
        (_enc_call8(0x20146, 0x20100), "call8 0x00020100"),
        (_enc_l32r(9, 0x20149, 0x1100C), "l32r a9,0x0001100c"),
        (_enc_s8i(2, 9, 2), "s8i a2,a9,0x2"),  # makes 0xd106 mutable with unknown value!
        (_enc_mov_n(10, 9), "mov.n a10,a9"),
        (_enc_call8(0x20151, 0x20100), "call8 0x00020100"),
        (_enc_retw_n(), "retw.n"),
    ], calls=(0x20100,))

    # SMU 0x20200: 2-trip stack-spilled loop writing 0x9700, 0x9704 (MUST NOT over-widen to 0x9708!)
    f_no_widen = emit_func(smu, 0x20200, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_l32r(4, 0x20203, 0x11010), "l32r a4,0x00011010"),
        (_enc_movi_n(5, 2), "movi.n a5,0x2"),
        (_enc_s32i_n(5, 1, 0), "s32i.n a5,a1,0x0"),
        # loop @ 0x2020a
        (_enc_ssi(0, 4, 0), "ssi f0,a4,0x0"),
        (_enc_addi_n(4, 4, 4), "addi.n a4,a4,0x4"),
        (_enc_l32i_n(6, 1, 0), "l32i.n a6,a1,0x0"),
        (_enc_addi_n(6, 6, -1), "addi.n a6,a6,-0x1"),
        (_enc_s32i_n(6, 1, 0), "s32i.n a6,a1,0x0"),
        (_enc_bnez(6, 0x20215, 0x2020A), "bnez a6,0x0002020a"),
        (_enc_retw_n(), "retw.n"),
    ])

    # MP5 synthetic layout:
    # - IRQ table at 0xe650 with core 0 IRQ 0x02 -> handler 0x2b26c
    # - Pure getter 0x2e614: ((a2 & 0x7f) - 2) / 4 with 9 -> 7
    # - Pure getter 0x26820: 0x7820 + a2 * 0x4c10
    # - Writer 0x2b26c: calls 0x2e614, writes u8 to 0xeb28 + core*0x520 + 2 (0xeb2a!)
    # - Writer 0x25d54: calls 0x26820(a2), addmi +0x800, ssi +0x10 (0x8030!)
    # - Caller 0x267a8: calls 0x25d54(0)
    struct.pack_into("<5I", mp5, MP5_IRQ_TABLE_VA, 0x000202E0, 0x01010702, 0, 2, 0x0002B26C)
    for addr, val in {
        0x18E3C: 0x00004C10,
        0x18E40: 0x00007820,
        0x19138: 0x0000EB28,
    }.items():
        struct.pack_into("<I", mp5, addr, val)

    f_mp5_get_base = emit_func(mp5, 0x26820, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_l32r(3, 0x26823, 0x18E3C), "l32r a3,0x00018e3c"),
        (_enc_mull(3, 2, 3), "mull a3,a2,a3"),
        (_enc_l32r(2, 0x26829, 0x18E40), "l32r a2,0x00018e40"),
        (_enc_add_n(2, 2, 3), "add.n a2,a2,a3"),
        (_enc_retw_n(), "retw.n"),
    ])
    f_mp5_get_core = emit_func(mp5, 0x2E614, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_movi_n(3, 4), "movi.n a3,0x4"),
        (_enc_extui(2, 2, 0, 7), "extui a2,a2,0x0,0x7"),
        (_enc_addi(2, 2, -2), "addi a2,a2,-0x2"),
        (_enc_quos(2, 2, 3), "quos a2,a2,a3"),
        (_enc_addi(4, 2, -9), "addi a4,a2,-0x9"),
        (_enc_movi_n(3, 7), "movi.n a3,0x7"),
        (_enc_moveqz(2, 3, 4), "moveqz a2,a3,a4"),
        (_enc_retw_n(), "retw.n"),
    ])
    f_mp5_core8 = emit_func(mp5, 0x2B26C, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_mov_n(10, 2), "mov.n a10,a2"),
        (_enc_call8(0x2B271, 0x2E614), "call8 0x0002e614"),
        (_enc_mov_n(2, 10), "mov.n a2,a10"),
        (_enc_l32r(12, 0x2B276, 0x19138), "l32r a12,0x00019138"),
        (_enc_movi(8, 0x520), "movi a8,0x520"),
        (_enc_mull(8, 2, 8), "mull a8,a2,a8"),
        (_enc_add_n(12, 12, 8), "add.n a12,a12,a8"),
        (_enc_s8i(10, 12, 2), "s8i a10,a12,0x2"),
        (_enc_retw_n(), "retw.n"),
    ], calls=(0x2E614,))
    f_mp5_tgt2 = emit_func(mp5, 0x25D54, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_mov_n(10, 2), "mov.n a10,a2"),
        (_enc_call8(0x25D59, 0x26820), "call8 0x00026820"),
        (_enc_addmi(3, 10, 0x800), "addmi a3,a10,0x800"),
        (_enc_ssi(0, 3, 0x10), "ssi f0,a3,0x10"),
        (_enc_retw_n(), "retw.n"),
    ], calls=(0x26820,))
    f_mp5_caller = emit_func(mp5, 0x267A8, [
        (_enc_entry(1, 0x20), "entry a1,0x20"),
        (_enc_l32r(4, 0x267AB, 0x19138), "l32r a4,0x00019138"),
        (_enc_movi_n(5, 0), "movi.n a5,0x0"),
        (_enc_s8i(5, 4, 0), "s8i a5,a4,0x0"),       # clear flag in RAM
        (_enc_memw(), "memw"),                      # volatile barrier must clear lmem!
        (_enc_l8ui(6, 4, 0), "l8ui a6,a4,0x0"),
        (_enc_bnez(6, 0x267BA, 0x267BF), "bnez a6,0x000267bf"),
        (_enc_movi_n(10, 0), "movi.n a10,0x0"),
        (_enc_call8(0x267BF, 0x25D54), "call8 0x00025d54"),
        (_enc_retw_n(), "retw.n"),
    ], calls=(0x25D54,))

    smu_study = {
        "schema": 1, "hardware_execution": False, "source_sha256": sha256_hex(bytes(smu)),
        "component": "SMU", "function_selection_truncated": False,
        "functions": [f_sp_loop, f_desc_writer, f_desc_caller, f_no_widen],
    }
    mp5_study = {
        "schema": 1, "hardware_execution": False, "source_sha256": sha256_hex(bytes(mp5)),
        "component": "MP5", "function_selection_truncated": False,
        "functions": [f_mp5_get_base, f_mp5_get_core, f_mp5_core8, f_mp5_tgt2, f_mp5_caller],
    }

    def _mk_word(idx, addr, init_u32, init_f32, mech="b100_averaged", status="unnamed_r9_target"):
        return {
            "index": idx,
            "byte_offset": fmt_hex(4 * idx, 3),
            "output_ram_address": fmt_hex(0x15B40 + 4 * idx),
            "baseline_status": status,
            "baseline_group": "granite-common-unlabelled" if status == "unnamed_r9_target" else "granite-common-r7-raw",
            "baseline_label": None,
            "baseline_unit": "unverified",
            "physical_unit_verified": False,
            "export_mechanism": mech,
            "source_smu_address": fmt_hex(addr),
            "source_image_initial_u32": fmt_hex(init_u32),
            "source_image_initial_f32": init_f32,
            "consumer_and_formatter_xrefs": [],
            "evidence_grade": "unreferenced_or_opaque",
        }

    syn_sweep = {
        "schema": "octool.r9.granite.pm241.sweep.v1",
        "schema_version": 1,
        "platform": "Synthetic Granite Selftest",
        "bios": "0000",
        "firmware_version": "0.0.0",
        "synthetic_test_input": True,
        "hardware_execution": False,
        "hardware_accessed": False,
        "same_boot_verified": False,
        "mp5_commit_verified": False,
        "physical_core_binding_verified": False,
        "physical_unit_verified": False,
        "runtime_write_enabled": False,
        "new_physical_units": {},
        "summary": {
            "total_common_words": 301,
            "named_baseline_words": 60,
            "unnamed_target_words": 241,
            "evidence_grade_counts_all_301": {"verified_producer": 293, "unreferenced_or_opaque": 8},
            "evidence_grade_counts_unnamed_241": {"verified_producer": 233, "unreferenced_or_opaque": 8},
        },
        "mp5_array_cross_check": {
            "core_rows": [{
                "row": 8, "baseline_status": "calibrated_firmware_unit",
                "baseline_label": "Core firmware code A (averaged)", "baseline_unit": "code",
                "physical_unit_verified": False, "slot0_mp5_address": "0x0000eb2a",
                "evidence_grade": "unreferenced_or_opaque",
            }],
            "target_rows": [{
                "row": 2, "baseline_status": "traced_uncalibrated_raw",
                "baseline_label": "CCD configuration mirror (averaged)", "baseline_unit": "unverified",
                "physical_unit_verified": False, "mp5_address": "0x00008030",
                "evidence_grade": "unreferenced_or_opaque",
            }],
        },
        "words": [
            _mk_word(41, 0x8C50, 0x3FC28F5C, 1.52),
            _mk_word(42, 0x8C54, 0x3FC28F5C, 1.52),  # mutable desc -> must stay opaque
            _mk_word(139, 0xC708, 0, 0.0, "direct_formatter_dpm_policy"),
            _mk_word(140, 0xC704, 0, 0.0, "direct_formatter_dpm_policy"),
            _mk_word(143, 0xC718, 0, 0.0, "direct_formatter_dpm_policy"),
            _mk_word(144, 0xC714, 0, 0.0, "direct_formatter_dpm_policy"),
            _mk_word(209, 0xAF54, 0x42B40000, 90.0, "direct_ram_copy"),
            _mk_word(213, 0x9708, 0x414CCCCD, 12.8, "direct_ram_copy"),  # outside 2-trip loop!
        ],
    }

    scratch_root = Path(__file__).resolve().parents[2] / ".tmp-codex" / "tmp"
    scratch_root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="op17-selftest-", dir=str(scratch_root)) as td:
        tdir = Path(td)
        (tdir / "smu").mkdir()
        (tdir / "mp5").mkdir()
        sw_p = tdir / "granite-pm241-sweep.json"
        sb_p = tdir / "smu.bin"
        mb_p = tdir / "mp5.bin"
        ss_p = tdir / "smu" / "smu-study.json"
        ms_p = tdir / "mp5" / "smu-study.json"
        sw_p.write_text(json.dumps(syn_sweep, indent=2) + "\n", encoding="utf-8")
        sb_p.write_bytes(bytes(smu))
        mb_p.write_bytes(bytes(mp5))
        ss_p.write_text(json.dumps(smu_study, indent=2) + "\n", encoding="utf-8")
        ms_p.write_text(json.dumps(mp5_study, indent=2) + "\n", encoding="utf-8")

        # 2. Verify sweep-JSON-only inventory mode fabricates nothing
        inv = run_opaque17_analysis(sw_p)
        assert inv["mode"] == "sweep_json_inventory_only"
        assert inv["raw_firmware_binaries_provided"] is False
        assert inv["summary"]["newly_resolved_unnamed_17"] == 0
        assert inv["summary"]["newly_resolved_mp5_2"] == 0

        # 3. Verify full byte-checked mode & determinism
        rep1 = run_opaque17_analysis(sw_p, sb_p, mb_p, allow_synthetic=True)
        rep2 = run_opaque17_analysis(sw_p, sb_p, mb_p, allow_synthetic=True)
        assert json.dumps(rep1, sort_keys=True) == json.dumps(rep2, sort_keys=True), "Non-deterministic!"

        by_idx = {w["index"]: w for w in rep1["opaque_unnamed_17_results"]}
        # Stack-spilled 4-trip loop resolves 139, 140, 143, 144 cleanly with exact +0x20/+0x30 separation
        for wi in (139, 140):
            assert by_idx[wi]["newly_resolved"] is True
            pcs = {p["instruction_va"] for p in by_idx[wi]["producer_functions"]}
            assert pcs == {"0x0002000c"}, f"Word {wi} over-widened into +0x30: {pcs}"
        for wi in (143, 144):
            assert by_idx[wi]["newly_resolved"] is True
            pcs = {p["instruction_va"] for p in by_idx[wi]["producer_functions"]}
            assert pcs == {"0x0002000f"}, f"Word {wi} wrong PCs: {pcs}"
        # Immutable descriptor resolves word 41, while mutable descriptor keeps word 42 opaque!
        assert by_idx[41]["newly_resolved"] is True
        assert by_idx[41]["resolution_category"] == "immutable_rom_descriptor_indexed_store"
        assert by_idx[42]["newly_resolved"] is False, "Mutable descriptor byte unexpectedly trusted!"
        # Unwritten ROM threshold 209 and post-loop word 213 stay strictly opaque!
        assert by_idx[209]["newly_resolved"] is False
        assert by_idx[209]["opaque_classification"] == "verified_rom_threshold_no_static_writer"
        assert by_idx[213]["newly_resolved"] is False, "2-trip stack-spilled loop over-widened into 0x9708!"
        # Both MP5 rows resolve via automatic pure-getter evaluation + IRQ table!
        c8 = rep1["opaque_mp5_2_results"]["core_rows"][0]
        t2 = rep1["opaque_mp5_2_results"]["target_rows"][0]
        assert c8["newly_resolved"] is True
        assert c8["producer_functions"][0]["function_va"] == "0x0002b26c"
        assert c8["producer_functions"][0]["instruction_va"] == "0x0002b281"
        assert t2["newly_resolved"] is True
        assert t2["producer_functions"][0]["function_va"] == "0x00025d54"
        assert t2["producer_functions"][0]["instruction_va"] == "0x00025d5f"

        # 4. Mutation guard 1: corrupted instruction byte MUST fail
        bad = json.loads(ss_p.read_text(encoding="utf-8"))
        bad["functions"][0]["instructions"][0]["bytes"] = "3641ff"
        bad_p = tdir / "smu" / "bad-study.json"
        bad_p.write_text(json.dumps(bad), encoding="utf-8")
        try:
            run_opaque17_analysis(sw_p, sb_p, mb_p, smu_study_path=bad_p, allow_synthetic=True)
        except ValueError as err:
            assert "Instruction byte mismatch" in str(err)
        else:
            raise AssertionError("Corrupted instruction byte unexpectedly passed!")

        # 5. Mutation guard 2: pinned BIOS 2503 SHA check rejects synthetic binary
        try:
            run_opaque17_analysis(sw_p, sb_p, mb_p, allow_synthetic=False)
        except ValueError as err:
            assert "Firmware SHA-256 mismatch" in str(err)
        else:
            raise AssertionError("Synthetic binary unexpectedly passed pinned SHA-256 check!")

    print(
        "PASS: firmware-granite-opaque17.py selftest verified "
        "(quos/mul16s ISA, stack-spilled 4-trip exact separation, immutable vs mutable descriptor guard, "
        "zero loop over-widening, ROM threshold negative proof, MP5 pure-getter/IRQ resolution, "
        "inventory-only mode, and 2 mutation guards)"
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--selftest", action="store_true", help="Run built-in unit & mutation self-tests")
    parser.add_argument("--sweep-json", type=Path, help="Path to R9 granite-pm241-sweep.json")
    parser.add_argument("--smu-bin", type=Path, help="Path to smu-62-54-body.bin")
    parser.add_argument("--mp5-bin", type=Path, help="Path to mp5-62-54-body.bin")
    parser.add_argument("--smu-study", type=Path, help="Optional path to Ghidra smu/smu-study.json")
    parser.add_argument("--mp5-study", type=Path, help="Optional path to Ghidra mp5/smu-study.json")
    parser.add_argument("--output", type=Path, help="Optional destination JSON report path")
    parser.add_argument("--allow-synthetic", action="store_true", help="Skip pinned BIOS 2503 SHA-256 check")
    args = parser.parse_args()

    if args.selftest:
        run_selftest()
        return

    if args.sweep_json is None:
        parser.error("Provide --selftest or --sweep-json <path>")
    if (args.smu_bin is None) ^ (args.mp5_bin is None):
        parser.error("Provide both --smu-bin and --mp5-bin together (or omit both for inventory-only mode)")

    report = run_opaque17_analysis(
        args.sweep_json,
        smu_bin_path=args.smu_bin,
        mp5_bin_path=args.mp5_bin,
        smu_study_path=args.smu_study,
        mp5_study_path=args.mp5_study,
        allow_synthetic=args.allow_synthetic,
    )
    if args.output is not None:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

    print(json.dumps({
        "schema": report["schema"],
        "mode": report["mode"],
        "same_boot_verified": report["same_boot_verified"],
        "mp5_commit_verified": report["mp5_commit_verified"],
        "physical_unit_verified": report["physical_unit_verified"],
        "runtime_write_enabled": report["runtime_write_enabled"],
        "summary": report["summary"],
    }, indent=2))


if __name__ == "__main__":
    main()

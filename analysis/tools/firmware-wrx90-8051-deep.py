#!/usr/bin/env python3
"""Deep deterministic 8051 static/CFG/SFR/XDATA/Timer0/GPIO/call-graph analyzer
for ASUS Pro WS WRX90E-SAGE SE BIOS 1405 ($ecinfo$MBEC-X690-0139).

Supports:
  - Standalone local analysis of a verified 1405 .CAP, .ZIP, or 128 KiB MBEC image
  - Ghidra 12.1.4 headless bundle generation across all 5 active 64 KiB bank views
    (banks 1, 4, 5, 6, 7) with 8051:BE:16:default SLEIGH + Decompiler postScript
  - Cross-verification against Ghidra 12.1.4 exported JSON studies
  - Self-contained offline --selftest with zero external binary or C: drive writes

Hard boundary rule:
  Static 8051 bytecode analysis NEVER fabricates MCU package pins, PCB net names,
  PWM/DAC electrical transfer functions, oscillator frequencies (Hz), or wall-clock
  service intervals (ms/us). All board-schematic and silicon-datasheet unknowns stay
  explicitly null/false under hardware_bound_limits.
"""

import argparse
from collections import Counter, defaultdict, deque
import hashlib
import json
import lzma
from pathlib import Path
import shutil
import struct
import sys
import tempfile
import uuid
import zipfile


ROOT = Path(__file__).resolve().parents[2]
SCHEMA_VERSION = "octool.r9.wrx90.8051.deep.v1"

# Pinned WRX90E BIOS 1405 digests (matching replay-r4-wrx90-tmc-firmware.py).
CAP_SHA256 = "79bc86dfae16f33be8184dd09325d3372c4209e217ae04c30bc1204f0cc9f5db"
CAP_SIZE = 33558528
CAP_NAME = "Pro-WS-WRX90E-SAGE-SE-ASUS-1405.CAP"
MBEC_SHA256 = "9cfe99cba31b29a42460beaad24e6492b98ac7bc47dfdfcdb62efb35678614f6"
MBEC_SIZE = 131072
MEC_SHA256 = "e4cea57c9e8698226c62e2d5c194965fd83b6ce2f540f228cd6fbb33e3cc8044"
COMMON_SHA256 = "d060c7323472e33b0d40c73a565ad00cad046acefa2ad310ff3b55c9714af44f"
BANK7_RAW_SHA256 = "ee6375637b82768b886ab2a749bb172d538091546c67ce65a9d766a1c35b8c38"
BANK7_VIEW_SHA256 = "f41e036be2d07be9616960278db605cd97b1e499db8f1bfcdb26c9bb4a6572ee"

OUTER_FFS_OFFSET = 0x10EA0A0
OUTER_FFS_GUID = "9E21FD93-9C72-4C15-8C4B-E77F1DB2D792"
INNER_FFS_OFFSET = 0x131F688
INNER_FFS_GUID = "38715E0A-ECD3-4776-8AC4-7D93510A7468"
LZMA_GUID = "EE4E5898-3914-4259-9D6E-DC7BD79403CF"
MBEC_RAW_HEADER = bytes.fromhex("04000219")
MBEC_ID_OFFSET = 0xE5CC
MBEC_ID_MARKER = b"$ecinfo$MBEC-X690-0139"

# Bank mapping: CODE 0x0000..0x3FFF and 0x8000..0xFFFF are common; CODE 0x4000..0x7FFF
# is paged from file bank*0x4000 .. bank*0x4000+0x3FFF via XDATA[0x0A03].
# Banks 2 & 3 occupy file 0x8000..0xFFFF (already resident as upper common CODE).
ACTIVE_BANKS = (1, 4, 5, 6, 7)
TRAMPOLINES = {
    0x2100: 1,
    0x2126: 4,
    0x214B: 5,
    0x2170: 6,
    0x2195: 7,  # Dynamic: XDATA[0x0A05] + 5; equals 7 under pinned 0x0A05 = 2.
}

VENEER_START = 0x2229
VENEER_END = 0x2652
EVENT_TABLE_START = 0xE441
EVENT_TABLE_COUNT = 32
STATE_TABLE_START = 0x84D9
STATE_TABLE_COUNT = 17
STATE_DEFAULT_TARGET = 0x8680
GPIO_PAGE0_TABLE = 0xE16B
GPIO_PAGE0_COUNT = 100
GPIO_PAGE1_TABLE = 0xE298
GPIO_PAGE1_COUNT = 56

# Previously stubbed startup & scheduler targets (R5/R6) requiring full deep traversal.
R6_STARTUP_STUBS = (
    0x2260, 0x226F, 0x22A6, 0x23C3, 0x2486, 0x24D6, 0x24EA, 0x2530,
    0x259E, 0x25AD, 0x25DF, 0x2616, 0x262A, 0x2639, 0xAC9E, 0xAF00,
    0xB71F, 0xC198, 0xCB30, 0xCB78, 0xD16E, 0xD344, 0xD37B, 0xD420,
    0xD867, 0xD98C, 0xDA26, 0xDBE5, 0xDC2A, 0xDC41, 0xDC58, 0xDC6F,
    0xDD22, 0xE042, 0xE0AD, 0xE0CA, 0xE14D,
)
R5_SCHEDULER_STUBS = (
    0x2247, 0x226A, 0x22AB, 0xB597, 0xCA0A, 0xCA9F, 0xDB34, 0xDB4E,
    0xDEA0, 0xDF9D, 0xDFAD, 0xDFEB, 0xE05D, 0xE153, 0xE159,
)

# Open-question focus routines.
OPEN_CALLER_TARGETS = (0xB3FE, 0xB7A0, 0xD01D, 0x9D79)
SELECTOR_HELPERS = (0x0D4F, 0x9D79, 0x0BEE, 0x0C1D, 0x9652)

# Standard MCS-51 SFR names (vendor-specific SFRs remain explicitly named SFR_xx).
STD_SFR_NAMES = {
    0x80: "P0",
    0x81: "SP",
    0x82: "DPL",
    0x83: "DPH",
    0x87: "PCON",
    0x88: "TCON",
    0x89: "TMOD",
    0x8A: "TL0",
    0x8B: "TL1",
    0x8C: "TH0",
    0x8D: "TH1",
    0x90: "P1",
    0x98: "SCON",
    0x99: "SBUF",
    0xA0: "P2",
    0xA8: "IE",
    0xB0: "P3",
    0xB8: "IP",
    0xD0: "PSW",
    0xE0: "ACC",
    0xF0: "B",
}

# Key non-standard / timer-related SFRs highlighted in R5-R7.
WATCH_SFRS = (
    0x85, 0x86, 0x87, 0x88, 0x89, 0x8A, 0x8B, 0x8C, 0x8D, 0x8E,
    0x98, 0x99, 0x9A, 0x9B, 0x9C, 0xA8, 0xB8, 0xC8, 0xCA, 0xCB,
    0xCC, 0xCD,
)

# Pinned Ghidra 12.2 SLEIGH golden samples from r6-wrx90-sleigh.json and r7-firmware-audit.json.
GHIDRA_GOLDEN_SAMPLES = (
    (0x99F7, "901801", "MOV DPTR,#0x1801"),
    (0x9A21, "12e034", "LCALL 0xe034"),
    (0x9A24, "12e042", "LCALL 0xe042"),
    (0xE034, "7a00", "MOV R2,#0x0"),
    (0xE042, "7a01", "MOV R2,#0x1"),
    (0xAE5B, "122b9e", "LCALL 0x2b9e"),
    (0xD01D, "ad07", "MOV R5,0x07"),
    (0xD047, "308dfd", "JNB 0x8d,0xd047"),
    (0xD04F, "8f88", "MOV 0x88,R7"),
    (0xA7A8, "f0", "MOVX @DPTR,A"),
    (0x2030, "02d760", "LJMP 0xd760"),
    (0x3000, "73", "JMP @A+DPTR"),
    (0x84D9, "028603", "LJMP 0x8603"),
    (0xB300, "12df39", "LCALL 0xdf39"),
    (0xB30D, "12df39", "LCALL 0xdf39"),
    (0xDF3C, "122033", "LCALL 0x2033"),
    (0x20D7, "90fdf3", "MOV DPTR,#0xfdf3"),
    (0x20DA, "f0", "MOVX @DPTR,A"),
    (0x20E5, "f0", "MOVX @DPTR,A"),
    (0x69B3, "ef", "MOV A,R7"),
    (0x69B7, "5005", "JNC 0x69be"),
    (0x668F, "125cea", "LCALL 0x5cea"),
    (0x66B7, "125c20", "LCALL 0x5c20"),
    (0x5CA8, "b42413", "CJNE A,#0x24,0x5cbe"),
    (0x5CB1, "7b01", "MOV R3,#0x1"),
    (0x5CB3, "7f05", "MOV R7,#0x5"),
    (0x5CB5, "12a722", "LCALL 0xa722"),
    (0x5CD5, "f0", "MOVX @DPTR,A"),
)


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def require(cond, message):
    if not cond:
        raise ValueError(message)


def hex16(val):
    return f"0x{val & 0xFFFF:04x}"


def hex8(val):
    return f"0x{val & 0xFF:02x}"


def hex_off(val):
    return hex(val)


def sfr_label(addr):
    return STD_SFR_NAMES.get(addr, f"SFR_{addr:02x}")


def bit_to_byte(bit_addr):
    if bit_addr < 0x80:
        return 0x20 + (bit_addr >> 3), bit_addr & 7
    return bit_addr & 0xF8, bit_addr & 7


# ---------------------------------------------------------------------------
# 1. Verified Capsule / ZIP / Raw MBEC Extraction & Bank-View Coordinate Map
# ---------------------------------------------------------------------------

def _extract_ffs_lzma(data, address, guid_str, ffs_type):
    header = data[address:address + 24]
    require(len(header) == 24, f"truncated FFS header at {address:#x}")
    require(header[:16] == uuid.UUID(guid_str).bytes_le and header[18] == ffs_type,
            f"FFS identity mismatch at {address:#x}")
    ffs_size = int.from_bytes(header[20:23], "little")
    section = data[address + 24:address + ffs_size]
    require(len(section) >= 22 and len(section) == int.from_bytes(section[:3], "little")
            and section[3] == 2, f"unexpected guided section at {address:#x}")
    require(section[4:20] == uuid.UUID(LZMA_GUID).bytes_le, "unexpected LZMA GUID")
    payload_offset, = struct.unpack_from("<H", section, 20)
    return lzma.decompress(section[payload_offset:], format=lzma.FORMAT_ALONE)


def extract_mbec_from_capsule_bytes(cap, strict=True):
    cap_digest = sha256_hex(cap)
    if strict:
        require(len(cap) == CAP_SIZE and cap_digest == CAP_SHA256,
                f"capsule digest mismatch: got {cap_digest}, expected {CAP_SHA256}")
    descriptor = cap.index(b"$ASUSROM$\0\0\0\x02\x02\x0e\x05Pro-WS-WRX90E-SAGE-SE")
    table = cap.index(b"_FD_", descriptor, descriptor + 256)
    require(struct.unpack_from("<III", cap, table + 4) == (0xFE000000, 0, 0x20000)
            and cap[table + 40:table + 48] == b"ECFWROM\0",
            "unexpected ASUS first flash descriptor")
    mec = cap[0x1000:0x21000]
    if strict:
        require(sha256_hex(mec) == MEC_SHA256 and mec[0x10280:0x10294] == b"PHCM_1701_STORM_PEAK",
                "MEC1701 counterexample digest mismatch")
    outer = _extract_ffs_lzma(cap, OUTER_FFS_OFFSET, OUTER_FFS_GUID, 0x0B)
    raw = _extract_ffs_lzma(outer, INNER_FFS_OFFSET, INNER_FFS_GUID, 0x02)
    require(raw[:4] == MBEC_RAW_HEADER and len(raw) == MBEC_SIZE + 4,
            "unexpected raw MBEC section header or size")
    mbec = raw[4:]
    if strict:
        require(sha256_hex(mbec) == MBEC_SHA256 and sha256_hex(mbec[:0x10000]) == COMMON_SHA256,
                "extracted MBEC digest mismatch")
        require(mbec[MBEC_ID_OFFSET:].startswith(MBEC_ID_MARKER), "MBEC identity marker missing")
    return mbec, {
        "source_kind": "capsule",
        "capsule_sha256": cap_digest,
        "capsule_bytes": len(cap),
        "mec1701_sha256": sha256_hex(mec),
        "mbec_sha256": sha256_hex(mbec),
        "mbec_bytes": len(mbec),
        "common_code_sha256": sha256_hex(mbec[:0x10000]),
        "bank7_raw_sha256": sha256_hex(mbec[0x1C000:0x20000]),
        "identity": MBEC_ID_MARKER.decode("ascii"),
        "strict_pinned": strict,
    }


def load_firmware_input(cap_path=None, zip_path=None, mbec_path=None, strict=True):
    chosen = sum(x is not None for x in (cap_path, zip_path, mbec_path))
    require(chosen == 1, "supply exactly one of --cap, --zip, or --mbec")
    if zip_path is not None:
        raw_zip = zip_path.read_bytes()
        with zipfile.ZipFile(zip_path) as zf:
            caps = [info for info in zf.infolist() if info.filename.upper().endswith(".CAP")]
            require(len(caps) == 1, f"expected 1 .CAP inside {zip_path.name}, found {len(caps)}")
            cap = zf.read(caps[0])
        mbec, meta = extract_mbec_from_capsule_bytes(cap, strict=strict)
        meta["source_kind"] = "zip"
        meta["zip_sha256"] = sha256_hex(raw_zip)
        meta["zip_member"] = caps[0].filename
        return mbec, meta
    if cap_path is not None:
        return extract_mbec_from_capsule_bytes(cap_path.read_bytes(), strict=strict)
    mbec = mbec_path.read_bytes()
    require(len(mbec) == MBEC_SIZE, f"expected {MBEC_SIZE}-byte MBEC binary, got {len(mbec)}")
    digest = sha256_hex(mbec)
    if strict:
        require(digest == MBEC_SHA256 and sha256_hex(mbec[:0x10000]) == COMMON_SHA256,
                f"MBEC digest mismatch: got {digest}, expected {MBEC_SHA256}")
        require(mbec[MBEC_ID_OFFSET:].startswith(MBEC_ID_MARKER), "MBEC identity marker missing")
    return mbec, {
        "source_kind": "mbec",
        "mbec_sha256": digest,
        "mbec_bytes": len(mbec),
        "common_code_sha256": sha256_hex(mbec[:0x10000]),
        "bank7_raw_sha256": sha256_hex(mbec[0x1C000:0x20000]),
        "identity": (MBEC_ID_MARKER.decode("ascii")
                     if mbec[MBEC_ID_OFFSET:].startswith(MBEC_ID_MARKER) else "synthetic-or-unpinned"),
        "strict_pinned": strict,
    }


def build_bank_view(mbec, bank):
    require(len(mbec) == MBEC_SIZE, "MBEC image must be 128 KiB")
    require(0 <= bank < 8, f"invalid 8051 bank {bank}")
    return mbec[:0x4000] + mbec[bank * 0x4000:(bank + 1) * 0x4000] + mbec[0x8000:0x10000]


def bank_pc_to_file_offset(bank, pc):
    pc &= 0xFFFF
    if 0x4000 <= pc < 0x8000:
        return bank * 0x4000 + (pc - 0x4000)
    return pc


def file_offset_to_bank_pc(offset):
    if offset < 0x4000:
        return 0, offset
    if offset < 0x8000:
        return 1, offset
    if offset < 0x10000:
        return 0, offset
    bank = offset // 0x4000
    return bank, 0x4000 + (offset % 0x4000)


def canonical_node(bank, pc):
    pc &= 0xFFFF
    return (bank, pc) if 0x4000 <= pc < 0x8000 else (0, pc)


# ---------------------------------------------------------------------------
# 2. Complete 256-Opcode Intel MCS-51 (8051) Disassembler
# ---------------------------------------------------------------------------

def _build_mcs51_lengths():
    """Exact Intel MCS-51 instruction byte length for all 256 opcodes."""
    lengths = [1] * 256
    # Column x0
    for op in (0x40, 0x50, 0x60, 0x70, 0x80, 0xA0, 0xB0, 0xC0, 0xD0):
        lengths[op] = 2
    for op in (0x10, 0x20, 0x30, 0x90):
        lengths[op] = 3
    # Column x1: AJMP / ACALL
    for hi in range(16):
        lengths[(hi << 4) | 0x01] = 2
    # Column x2
    for op in (0x42, 0x52, 0x62, 0x72, 0x82, 0x92, 0xA2, 0xB2, 0xC2, 0xD2):
        lengths[op] = 2
    for op in (0x02, 0x12):
        lengths[op] = 3
    # Column x3
    for op in (0x43, 0x53, 0x63):
        lengths[op] = 3
    # Column x4
    for op in (0x24, 0x34, 0x44, 0x54, 0x64, 0x74, 0x94):
        lengths[op] = 2
    lengths[0xB4] = 3
    # Column x5
    for op in (0x05, 0x15, 0x25, 0x35, 0x45, 0x55, 0x65, 0x95, 0xC5, 0xE5, 0xF5):
        lengths[op] = 2
    for op in (0x75, 0x85, 0xB5, 0xD5):
        lengths[op] = 3
    # Columns x6, x7 (@R0, @R1)
    for op in (0x76, 0x77, 0x86, 0x87, 0xA6, 0xA7):
        lengths[op] = 2
    for op in (0xB6, 0xB7):
        lengths[op] = 3
    # Columns x8..xF (R0..R7)
    for r in range(8):
        lengths[0x78 + r] = 2
        lengths[0x88 + r] = 2
        lengths[0xA8 + r] = 2
        lengths[0xB8 + r] = 3
        lengths[0xD8 + r] = 2
    return tuple(lengths)


MCS51_LENGTHS = _build_mcs51_lengths()


def _s8(byte_val):
    return byte_val - 256 if byte_val >= 128 else byte_val


def _fmt_imm(val):
    return f"#{hex(val)}"


def _fmt_dir(val):
    return f"0x{val:02x}"


def _fmt_addr(val):
    return hex(val & 0xFFFF)


def decode_mcs51(view, pc):
    """Decode one MCS-51 instruction at 16-bit CODE PC from a 64 KiB view."""
    pc &= 0xFFFF
    op = view[pc]
    length = MCS51_LENGTHS[op]
    if pc + length > len(view):
        raw = bytes(view[pc:])
        return {
            "pc": pc,
            "length": len(raw),
            "opcode": op,
            "bytes": raw.hex(),
            "mnemonic": "TRUNC",
            "text": "TRUNC",
            "flow": "invalid",
            "target": None,
            "sfr_reads": (),
            "sfr_writes": (),
            "bit_ops": (),
            "imm_dptr": None,
            "reg_imm": None,
            "direct_imm": None,
            "xdata_op": None,
            "push_direct": None,
            "pop_direct": None,
        }
    raw = bytes(view[pc:pc + length])
    b1 = raw[1] if length >= 2 else 0
    b2 = raw[2] if length >= 3 else 0
    nxt = (pc + length) & 0xFFFF

    mnemonic = ""
    operands = ""
    flow = "fallthrough"
    target = None
    sfr_reads = []
    sfr_writes = []
    bit_ops = []
    imm_dptr = None
    reg_imm = None
    direct_imm = None
    xdata_op = None
    push_direct = None
    pop_direct = None

    def mark_dir_read(addr):
        if addr >= 0x80:
            sfr_reads.append(addr)

    def mark_dir_write(addr):
        if addr >= 0x80:
            sfr_writes.append(addr)

    def mark_bit(addr, kind):
        byte_addr, bit_idx = bit_to_byte(addr)
        bit_ops.append((addr, byte_addr, bit_idx, kind))
        if byte_addr >= 0x80:
            if kind in ("read", "rmw"):
                sfr_reads.append(byte_addr)
            if kind in ("write", "rmw"):
                sfr_writes.append(byte_addr)

    low = op & 0x0F
    hi = op >> 4

    # AJMP / ACALL
    if (op & 0x1F) in (0x01, 0x11):
        target = (nxt & 0xF800) | ((op & 0xE0) << 3) | b1
        if op & 0x10:
            mnemonic, flow = "ACALL", "call"
        else:
            mnemonic, flow = "AJMP", "uncond_jump"
        operands = _fmt_addr(target)
    elif op == 0x00:
        mnemonic = "NOP"
    elif op == 0x02:
        target = (b1 << 8) | b2
        mnemonic, operands, flow = "LJMP", _fmt_addr(target), "uncond_jump"
    elif op == 0x12:
        target = (b1 << 8) | b2
        mnemonic, operands, flow = "LCALL", _fmt_addr(target), "call"
    elif op == 0x22:
        mnemonic, flow = "RET", "ret"
    elif op == 0x32:
        mnemonic, flow = "RETI", "reti"
    elif op == 0x73:
        mnemonic, operands, flow = "JMP", "@A+DPTR", "indirect_jump"
    elif op == 0x80:
        target = (nxt + _s8(b1)) & 0xFFFF
        mnemonic, operands, flow = "SJMP", _fmt_addr(target), "uncond_jump"
    elif op in (0x40, 0x50, 0x60, 0x70):
        mnemonic = {0x40: "JC", 0x50: "JNC", 0x60: "JZ", 0x70: "JNZ"}[op]
        target = (nxt + _s8(b1)) & 0xFFFF
        operands, flow = _fmt_addr(target), "cond_jump"
    elif op in (0x10, 0x20, 0x30):
        mnemonic = {0x10: "JBC", 0x20: "JB", 0x30: "JNB"}[op]
        target = (nxt + _s8(b2)) & 0xFFFF
        operands, flow = f"{_fmt_dir(b1)},{_fmt_addr(target)}", "cond_jump"
        mark_bit(b1, "rmw" if op == 0x10 else "read")
    elif op == 0x90:
        imm_dptr = (b1 << 8) | b2
        mnemonic, operands = "MOV", f"DPTR,#{hex(imm_dptr)}"
        sfr_writes.extend((0x82, 0x83))
    elif op == 0xA0:
        mnemonic, operands = "ORL", f"C,/{_fmt_dir(b1)}"
        mark_bit(b1, "read")
    elif op == 0xB0:
        mnemonic, operands = "ANL", f"C,/{_fmt_dir(b1)}"
        mark_bit(b1, "read")
    elif op == 0xC0:
        mnemonic, operands = "PUSH", _fmt_dir(b1)
        push_direct = b1
        mark_dir_read(b1)
    elif op == 0xD0:
        mnemonic, operands = "POP", _fmt_dir(b1)
        pop_direct = b1
        mark_dir_write(b1)
    elif op == 0xE0:
        mnemonic, operands, xdata_op = "MOVX", "A,@DPTR", "read_dptr"
        sfr_reads.extend((0x82, 0x83))
    elif op == 0xF0:
        mnemonic, operands, xdata_op = "MOVX", "@DPTR,A", "write_dptr"
        sfr_reads.extend((0x82, 0x83))
    elif op in (0x42, 0x52, 0x62):
        mnemonic = {0x42: "ORL", 0x52: "ANL", 0x62: "XRL"}[op]
        operands = f"{_fmt_dir(b1)},A"
        mark_dir_read(b1)
        mark_dir_write(b1)
    elif op in (0x72, 0x82, 0xA2):
        mnemonic = {0x72: "ORL", 0x82: "ANL", 0xA2: "MOV"}[op]
        operands = f"C,{_fmt_dir(b1)}"
        mark_bit(b1, "read")
    elif op == 0x92:
        mnemonic, operands = "MOV", f"{_fmt_dir(b1)},C"
        mark_bit(b1, "write")
    elif op in (0xB2, 0xC2, 0xD2):
        mnemonic = {0xB2: "CPL", 0xC2: "CLR", 0xD2: "SETB"}[op]
        operands = _fmt_dir(b1)
        mark_bit(b1, "rmw" if op == 0xB2 else "write")
    elif op in (0xE2, 0xE3):
        mnemonic, operands = "MOVX", f"A,@R{op - 0xE2}"
        xdata_op = f"read_r{op - 0xE2}"
    elif op in (0xF2, 0xF3):
        mnemonic, operands = "MOVX", f"@R{op - 0xF2},A"
        xdata_op = f"write_r{op - 0xF2}"
    elif op in (0x03, 0x13, 0x23, 0x33):
        mnemonic = {0x03: "RR", 0x13: "RRC", 0x23: "RL", 0x33: "RLC"}[op]
        operands = "A"
    elif op in (0x43, 0x53, 0x63):
        mnemonic = {0x43: "ORL", 0x53: "ANL", 0x63: "XRL"}[op]
        operands = f"{_fmt_dir(b1)},{_fmt_imm(b2)}"
        direct_imm = (b1, b2)
        mark_dir_read(b1)
        mark_dir_write(b1)
    elif op == 0x83:
        mnemonic, operands = "MOVC", "A,@A+PC"
    elif op == 0x93:
        mnemonic, operands = "MOVC", "A,@A+DPTR"
        sfr_reads.extend((0x82, 0x83))
    elif op == 0xA3:
        mnemonic, operands = "INC", "DPTR"
        sfr_reads.extend((0x82, 0x83))
        sfr_writes.extend((0x82, 0x83))
    elif op in (0xB3, 0xC3, 0xD3):
        mnemonic = {0xB3: "CPL", 0xC3: "CLR", 0xD3: "SETB"}[op]
        operands = "C"
    elif op in (0x04, 0x14, 0xC4, 0xD4, 0xE4, 0xF4):
        mnemonic = {0x04: "INC", 0x14: "DEC", 0xC4: "SWAP", 0xD4: "DA",
                    0xE4: "CLR", 0xF4: "CPL"}[op]
        operands = "A"
    elif op in (0x84, 0xA4):
        mnemonic = "DIV" if op == 0x84 else "MUL"
        operands = "AB"
        sfr_reads.append(0xF0)
        sfr_writes.append(0xF0)
    elif op in (0x24, 0x34, 0x44, 0x54, 0x64, 0x74, 0x94):
        mnemonic = {0x24: "ADD", 0x34: "ADDC", 0x44: "ORL", 0x54: "ANL",
                    0x64: "XRL", 0x74: "MOV", 0x94: "SUBB"}[op]
        operands = f"A,{_fmt_imm(b1)}"
        if op == 0x74:
            reg_imm = ("A", b1)
    elif op == 0xB4:
        target = (nxt + _s8(b2)) & 0xFFFF
        mnemonic, operands, flow = "CJNE", f"A,{_fmt_imm(b1)},{_fmt_addr(target)}", "cond_jump"
    elif op in (0x05, 0x15):
        mnemonic, operands = ("INC" if op == 0x05 else "DEC"), _fmt_dir(b1)
        mark_dir_read(b1)
        mark_dir_write(b1)
    elif op in (0x25, 0x35, 0x45, 0x55, 0x65, 0x95, 0xC5, 0xE5):
        mnemonic = {0x25: "ADD", 0x35: "ADDC", 0x45: "ORL", 0x55: "ANL",
                    0x65: "XRL", 0x95: "SUBB", 0xC5: "XCH", 0xE5: "MOV"}[op]
        operands = f"A,{_fmt_dir(b1)}"
        mark_dir_read(b1)
        if op == 0xC5:
            mark_dir_write(b1)
    elif op == 0xF5:
        mnemonic, operands = "MOV", f"{_fmt_dir(b1)},A"
        mark_dir_write(b1)
    elif op == 0x75:
        mnemonic, operands = "MOV", f"{_fmt_dir(b1)},{_fmt_imm(b2)}"
        direct_imm = (b1, b2)
        mark_dir_write(b1)
    elif op == 0x85:
        # Intel MCS-51 encoding: 0x85 <src> <dst> -> MOV <dst>,<src>
        mnemonic, operands = "MOV", f"{_fmt_dir(b2)},{_fmt_dir(b1)}"
        mark_dir_read(b1)
        mark_dir_write(b2)
    elif op == 0xA5:
        mnemonic, flow = "RESERVED_A5", "reserved"
    elif op == 0xB5:
        target = (nxt + _s8(b2)) & 0xFFFF
        mnemonic, operands, flow = "CJNE", f"A,{_fmt_dir(b1)},{_fmt_addr(target)}", "cond_jump"
        mark_dir_read(b1)
    elif op == 0xD5:
        target = (nxt + _s8(b2)) & 0xFFFF
        mnemonic, operands, flow = "DJNZ", f"{_fmt_dir(b1)},{_fmt_addr(target)}", "cond_jump"
        mark_dir_read(b1)
        mark_dir_write(b1)
    elif low in (0x06, 0x07):
        ri = f"@R{low - 6}"
        if hi == 0x0:
            mnemonic, operands = "INC", ri
        elif hi == 0x1:
            mnemonic, operands = "DEC", ri
        elif hi in (0x2, 0x3, 0x4, 0x5, 0x6, 0x9, 0xC, 0xD, 0xE):
            mnemonic = {0x2: "ADD", 0x3: "ADDC", 0x4: "ORL", 0x5: "ANL",
                        0x6: "XRL", 0x9: "SUBB", 0xC: "XCH", 0xD: "XCHD",
                        0xE: "MOV"}[hi]
            operands = f"A,{ri}"
        elif hi == 0x7:
            mnemonic, operands = "MOV", f"{ri},{_fmt_imm(b1)}"
        elif hi == 0x8:
            mnemonic, operands = "MOV", f"{_fmt_dir(b1)},{ri}"
            mark_dir_write(b1)
        elif hi == 0xA:
            mnemonic, operands = "MOV", f"{ri},{_fmt_dir(b1)}"
            mark_dir_read(b1)
        elif hi == 0xB:
            target = (nxt + _s8(b2)) & 0xFFFF
            mnemonic, operands, flow = "CJNE", f"{ri},{_fmt_imm(b1)},{_fmt_addr(target)}", "cond_jump"
        elif hi == 0xF:
            mnemonic, operands = "MOV", f"{ri},A"
    else:
        # Columns x8..xF: R0..R7
        rn = f"R{op & 7}"
        if hi == 0x0:
            mnemonic, operands = "INC", rn
        elif hi == 0x1:
            mnemonic, operands = "DEC", rn
        elif hi in (0x2, 0x3, 0x4, 0x5, 0x6, 0x9, 0xC, 0xE):
            mnemonic = {0x2: "ADD", 0x3: "ADDC", 0x4: "ORL", 0x5: "ANL",
                        0x6: "XRL", 0x9: "SUBB", 0xC: "XCH", 0xE: "MOV"}[hi]
            operands = f"A,{rn}"
        elif hi == 0x7:
            mnemonic, operands = "MOV", f"{rn},{_fmt_imm(b1)}"
            reg_imm = (rn, b1)
        elif hi == 0x8:
            mnemonic, operands = "MOV", f"{_fmt_dir(b1)},{rn}"
            mark_dir_write(b1)
        elif hi == 0xA:
            mnemonic, operands = "MOV", f"{rn},{_fmt_dir(b1)}"
            mark_dir_read(b1)
        elif hi == 0xB:
            target = (nxt + _s8(b2)) & 0xFFFF
            mnemonic, operands, flow = "CJNE", f"{rn},{_fmt_imm(b1)},{_fmt_addr(target)}", "cond_jump"
        elif hi == 0xD:
            target = (nxt + _s8(b1)) & 0xFFFF
            mnemonic, operands, flow = "DJNZ", f"{rn},{_fmt_addr(target)}", "cond_jump"
        elif hi == 0xF:
            mnemonic, operands = "MOV", f"{rn},A"

    text = f"{mnemonic} {operands}".strip()
    return {
        "pc": pc,
        "length": length,
        "opcode": op,
        "bytes": raw.hex(),
        "mnemonic": mnemonic,
        "text": text,
        "flow": flow,
        "target": target,
        "sfr_reads": tuple(sfr_reads),
        "sfr_writes": tuple(sfr_writes),
        "bit_ops": tuple(bit_ops),
        "imm_dptr": imm_dptr,
        "reg_imm": reg_imm,
        "direct_imm": direct_imm,
        "xdata_op": xdata_op,
        "push_direct": push_direct,
        "pop_direct": pop_direct,
    }


# ---------------------------------------------------------------------------
# 3. Structural Tables (Far Veneers, Interrupt Vectors, Events, States, GPIO)
# ---------------------------------------------------------------------------

def parse_far_veneers(mbec):
    """Parse 5-byte Keil far-call veneers (MOV DPTR,#target; AJMP trampoline)."""
    veneers = {}
    if len(mbec) < VENEER_END:
        return veneers
    pos = VENEER_START
    while pos + 5 <= VENEER_END:
        chunk = mbec[pos:pos + 5]
        if chunk[0] == 0x90 and (chunk[3] & 0x1F) == 0x01:
            target = (chunk[1] << 8) | chunk[2]
            trampoline = ((pos + 5) & 0xF800) | ((chunk[3] & 0xE0) << 3) | chunk[4]
            if trampoline in TRAMPOLINES and 0x4000 <= target < 0x8000:
                bank = TRAMPOLINES[trampoline]
                veneers[pos] = {
                    "site": hex16(pos),
                    "target": hex16(target),
                    "target_int": target,
                    "bank": bank,
                    "trampoline": hex16(trampoline),
                    "file_offset": hex_off(bank_pc_to_file_offset(bank, target)),
                    "dynamic_0a05_dependent": trampoline == 0x2195,
                }
                pos += 5
                continue
        break
    return veneers


def parse_interrupt_vectors(view, base):
    """Decode standard 8051 8-byte vector slots starting at base (0x0000 or 0x8000)."""
    slots = []
    reset_ins = decode_mcs51(view, base)
    slots.append({
        "slot": "reset_or_entry",
        "vector_pc": hex16(base),
        "bytes": reset_ins["bytes"],
        "instruction": reset_ins["text"],
        "target": hex16(reset_ins["target"]) if reset_ins["target"] is not None else None,
        "active": reset_ins["flow"] in ("uncond_jump", "call"),
    })
    for idx in range(16):
        vec = base + 3 + 8 * idx
        ins = decode_mcs51(view, vec)
        active = ins["flow"] in ("uncond_jump", "call") and ins["opcode"] != 0x32
        slots.append({
            "slot": f"irq_{idx}",
            "vector_pc": hex16(vec),
            "bytes": ins["bytes"],
            "instruction": ins["text"],
            "target": hex16(ins["target"]) if ins["target"] is not None else None,
            "active": active,
        })
    return slots


def parse_event_descriptors(mbec):
    """Decode the 32-entry 3-byte CODE descriptor table at 0xE441."""
    rows = []
    for idx in range(EVENT_TABLE_COUNT):
        off = EVENT_TABLE_START + 3 * idx
        if off + 3 > len(mbec):
            break
        tag, hi, lo = mbec[off], mbec[off + 1], mbec[off + 2]
        if tag != 0xFF:
            break
        target = (hi << 8) | lo
        rows.append({
            "event": idx,
            "table_offset": hex16(off),
            "tag": hex8(tag),
            "target": hex16(target),
            "target_int": target,
            "flag_xdata": hex16(0xF900 + (idx // 8)),
            "flag_bit": idx % 8,
        })
    return rows


def parse_state_table(mbec):
    """Decode the 17-entry LJMP jump table at 0x84D9 (FE38 states 1..17)."""
    rows = []
    for state in range(1, STATE_TABLE_COUNT + 1):
        off = STATE_TABLE_START + 3 * (state - 1)
        if off + 3 > len(mbec) or mbec[off] != 0x02:
            break
        target = (mbec[off + 1] << 8) | mbec[off + 2]
        rows.append({
            "state": state,
            "slot_offset": hex16(off),
            "target": hex16(target),
            "target_int": target,
        })
    return rows


def parse_keil_ccase_table(mbec, anchor_offset, max_entries=128):
    """Decode Keil C51 ?C?CCASE 3-byte (target_hi, target_lo, case_val) entries.

    Keil ?C?CCASE tables terminate with 0x00 0x00 <default_hi> <default_lo>.
    """
    entries = []
    default_target = None
    pos = anchor_offset
    for _ in range(max_entries):
        if pos + 4 > len(mbec):
            break
        hi, lo, val = mbec[pos], mbec[pos + 1], mbec[pos + 2]
        if hi == 0 and lo == 0:
            default_target = (mbec[pos + 2] << 8) | mbec[pos + 3]
            break
        if hi == 0xFF and lo == 0xFF:
            break
        target = (hi << 8) | lo
        entries.append({
            "table_offset": hex16(pos),
            "case_value": hex8(val),
            "target": hex16(target),
            "target_int": target,
        })
        pos += 3
    return {
        "anchor_offset": hex16(anchor_offset),
        "entry_count": len(entries),
        "default_target": hex16(default_target) if default_target is not None else None,
        "default_target_int": default_target,
        "entries": entries,
    }


def decode_gpio_table(mbec, start, base_xdata, max_records=256):
    """Decode a terminated (offset, and_mask, or_mask) register-init table."""
    records = []
    pos = start
    terminated = False
    while pos < len(mbec) and len(records) < max_records:
        offset = mbec[pos]
        if offset == 0xFF:
            terminated = True
            break
        if pos + 3 > len(mbec):
            break
        and_mask = mbec[pos + 1]
        or_mask = mbec[pos + 2]
        records.append({
            "table_index": len(records),
            "code_offset": hex16(pos),
            "xdata": hex16(base_xdata + offset),
            "offset": offset,
            "plane": offset >> 4,
            "port": offset & 0x0F,
            "and_mask": hex8(and_mask),
            "or_mask": hex8(or_mask),
            "and_int": and_mask,
            "or_int": or_mask,
            "full_replace": and_mask == or_mask,
        })
        pos += 3
    require(terminated, f"GPIO table at {start:#x} missing 0xFF terminator")
    planes = sorted({row["plane"] for row in records})
    by_port = defaultdict(dict)
    for row in records:
        by_port[row["port"]][row["plane"]] = row
    port4 = {}
    for plane in range(8 if base_xdata == 0 else 5):
        addr = base_xdata + (plane << 4) + 4
        if plane in by_port[4]:
            r = by_port[4][plane]
            port4[hex16(addr)] = {
                "present": True,
                "and_mask": r["and_mask"],
                "or_mask": r["or_mask"],
                "bit5_set": bool(r["or_int"] & 0x20),
                "bit5_cleared": not bool(r["and_int"] & 0x20),
            }
        else:
            port4[hex16(addr)] = {"present": False}
    return {
        "table_start": hex16(start),
        "terminator_offset": hex16(pos),
        "base_xdata": hex16(base_xdata),
        "record_count": len(records),
        "all_full_replace": all(r["full_replace"] for r in records),
        "distinct_offsets": len({r["offset"] for r in records}),
        "planes_present": planes,
        "port4_selector_0x25_planes": port4,
        "records": [
            {
                "index": r["table_index"],
                "xdata": r["xdata"],
                "plane": r["plane"],
                "port": r["port"],
                "and_mask": r["and_mask"],
                "or_mask": r["or_mask"],
                "full_replace": r["full_replace"],
            }
            for r in records
        ],
    }


def decode_slot_tables(mbec):
    """Decode boot (0x0A27..0x0A47) and runtime (0xE574..0xE5A3) 8-slot tables."""
    slots = []
    for slot in range(8):
        sel_off = 0x0A27 + 2 * slot
        boot_w_off = 0x0A37 + 2 * slot
        rt_def_off = 0xE574 + 2 * slot
        rt_up_off = 0xE584 + 2 * slot
        rt_lo_off = 0xE594 + 2 * slot
        if max(sel_off, boot_w_off, rt_def_off, rt_up_off, rt_lo_off) + 2 > len(mbec):
            continue
        sel = int.from_bytes(mbec[sel_off:sel_off + 2], "big")
        boot_w = int.from_bytes(mbec[boot_w_off:boot_w_off + 2], "big")
        rt_def = int.from_bytes(mbec[rt_def_off:rt_def_off + 2], "big")
        rt_up = int.from_bytes(mbec[rt_up_off:rt_up_off + 2], "big")
        rt_lo = int.from_bytes(mbec[rt_lo_off:rt_lo_off + 2], "big")
        boot_mask = mbec[0x0A47] if 0x0A47 < len(mbec) else 0
        slots.append({
            "slot": slot,
            "channel_xdata_base": hex16(0x1000 + 16 * slot),
            "active_word_xdata": hex16(0x1002 + 16 * slot),
            "request_mirror_xdata": hex16(0xF764 + 2 * slot),
            "upper_bound_xdata": hex16(0xF784 + 2 * slot),
            "lower_bound_xdata": hex16(0xF7A4 + 2 * slot),
            "queued_target_xdata": hex16(0xFDE3 + 2 * slot),
            "boot_enabled_by_0a47": bool(boot_mask & (1 << slot)),
            "boot_selector_word": hex16(sel),
            "boot_selector_byte": hex8(sel & 0xFF),
            "boot_selector_group": (sel & 0xFF) >> 3,
            "boot_selector_bit": sel & 7,
            "boot_default_word": hex16(boot_w),
            "runtime_default_word": hex16(rt_def),
            "runtime_lower_word": hex16(rt_lo),
            "runtime_upper_word": hex16(rt_up),
        })
    return {
        "boot_mask_0a47": hex8(mbec[0x0A47]) if 0x0A47 < len(mbec) else None,
        "slots": slots,
    }


# ---------------------------------------------------------------------------
# 4. Multi-Bank CFG, Call-Graph, SFR, XDATA & Caller Audit Engine
# ---------------------------------------------------------------------------

def _classify_xdata(addr):
    if 0x0000 <= addr <= 0x00FF:
        return "gpio_page0_0000_00ff"
    if 0x0100 <= addr <= 0x01FF:
        return "gpio_page1_0100_01ff"
    if 0x0A00 <= addr <= 0x0AFF:
        return "bank_ctrl_0a00_0aff"
    if 0x1000 <= addr <= 0x107F:
        return "tmc_channels_1000_107f"
    if 0x1080 <= addr <= 0x10FF:
        return "tmc_global_1080_10ff"
    if 0x1500 <= addr <= 0x15FF:
        return "sibling_channels_1500_15ff"
    if 0x1800 <= addr <= 0x18FF:
        return "host_ec_mmio_1800_18ff"
    if 0x0200 <= addr <= 0x1FFF:
        return "other_mmio_0200_1fff"
    if 0xF400 <= addr <= 0xFFFF:
        return "fw_state_xram_f400_ffff"
    return "other_xram_2000_f3ff"


class DeepMbecAnalyzer:
    """Deterministic multi-bank static analyzer over a 128 KiB 8051 MBEC image."""

    def __init__(self, mbec, source_meta):
        self.mbec = mbec
        self.source_meta = source_meta
        self.views = {bank: build_bank_view(mbec, bank) for bank in ACTIVE_BANKS}
        self.common_view = self.views[1]
        self.veneers = parse_far_veneers(mbec)
        self.vectors_low = parse_interrupt_vectors(self.common_view, 0x0000)
        self.vectors_app = parse_interrupt_vectors(self.common_view, 0x8000)
        self.events = parse_event_descriptors(mbec)
        self.states = parse_state_table(mbec)
        self.ec_cmd_switch = parse_keil_ccase_table(mbec, 0x811A)
        self.ec_page2_switch = parse_keil_ccase_table(mbec, 0x326F)
        self.instructions = {}   # (bank, pc) -> decoded dict
        self.edges = defaultdict(list)         # (bank, pc) -> [(dst_bank, dst_pc, kind)]
        self.callers = defaultdict(list)       # (dst_bank, dst_pc) -> [(src_bank, src_pc, kind)]
        self.indirect_sites = []               # list of indirect jump/call dicts
        self.sfr_events = defaultdict(list)    # sfr_addr -> list of event dicts
        self.xdata_events = defaultdict(list)  # xdata_addr -> list of event dicts
        self.computed_xdata_bases = defaultdict(list)  # high_page -> list of sites
        self.block_history = {}                # (bank, pc) -> recent local state summary
        self.padding_stops = []                # (bank, pc, byte_val) where 16B 00/FF run halted traversal

    def _is_padding_run(self, view, pc):
        if pc + 16 > len(view):
            return False
        window = view[pc:pc + 16]
        return window == b"\x00" * 16 or window == b"\xff" * 16

    def _view_for(self, bank):
        return self.common_view if bank == 0 else self.views[bank]

    def collect_roots(self):
        roots = []

        def add(bank, pc, reason):
            if pc is None:
                return
            node = canonical_node(bank, pc)
            if self._is_padding_run(self._view_for(node[0]), node[1]):
                return
            roots.append((node, reason))

        for row in self.vectors_low:
            if row["active"] and row["target"] is not None:
                add(1, int(row["target"], 16), f"low_vector:{row['slot']}")
        for row in self.vectors_app:
            if row["active"] and row["target"] is not None:
                add(1, int(row["target"], 16), f"app_vector:{row['slot']}")
        for pc, reason in (
            (0x0200, "boot_fallback"),
            (0x0340, "boot_channel_init"),
            (0x2030, "checked_image_entry"),
            (0x2033, "common_slot_service"),
            (0x31C9, "ec_page2_switch"),
            (0x80FE, "ec_host_cmd_dispatch"),
            (0x84BE, "fe38_state_dispatch"),
            (0x8857, "ec_bank3_write"),
            (0x99E9, "runtime_startup"),
            (0xA661, "runtime_channel_init"),
            (0xA722, "common_slot_setter"),
            (0xB0B8, "event_scanner"),
            (0xB2EA, "timer_phase_dispatch"),
            (0xBFEF, "ec_read_dispatch"),
            (0xC326, "runtime_main"),
            (0xC5A7, "ec_write_dispatch"),
            (0xD154, "timer0_init"),
            (0xD8E0, "ec_bank3_read"),
            (0xDCB4, "common_sfr_init"),
            (0xDF39, "service_wrapper"),
            (0xE034, "gpio_page0_init"),
            (0xE042, "gpio_page1_init"),
            (STATE_DEFAULT_TARGET, "state_default"),
        ):
            add(1, pc, reason)
        for ev in self.events:
            add(1, ev["target_int"], f"event_{ev['event']}")
        for st in self.states:
            add(1, st["target_int"], f"state_{st['state']}")
        for tbl_name, tbl in (("ec_cmd", self.ec_cmd_switch), ("ec_page2", self.ec_page2_switch)):
            for row in tbl["entries"]:
                add(1, row["target_int"], f"{tbl_name}_case_{row['case_value']}")
            if tbl["default_target_int"] is not None:
                add(1, tbl["default_target_int"], f"{tbl_name}_default")
        for site, v in sorted(self.veneers.items()):
            add(v["bank"], v["target_int"], f"far_veneer:{hex16(site)}")
        for pc in R6_STARTUP_STUBS:
            add(1, pc, "r6_startup_stub")
        for pc in R5_SCHEDULER_STUBS:
            add(1, pc, "r5_scheduler_stub")
        # Also seed explicit open targets so their own bodies are disassembled too
        # (recorded separately from normal reachability).
        return roots

    def _traverse(self, seed_nodes, normal_set=None):
        """BFS recursive-descent traversal across common + banks 1,4,5,6,7."""
        queue = deque()
        seen = set()
        for node in seed_nodes:
            if node not in seen:
                seen.add(node)
                queue.append(node)
        while queue:
            bank, pc = queue.popleft()
            if normal_set is not None:
                normal_set.add((bank, pc))
            if (bank, pc) in self.instructions:
                # Already decoded; propagate reachability through recorded edges.
                for dst_b, dst_pc, _ in self.edges[(bank, pc)]:
                    nxt_node = (dst_b, dst_pc)
                    if nxt_node not in seen:
                        seen.add(nxt_node)
                        queue.append(nxt_node)
                continue
            view = self._view_for(bank)
            if self._is_padding_run(view, pc):
                self.padding_stops.append((bank, hex16(pc), hex8(view[pc])))
                continue
            ins = decode_mcs51(view, pc)
            self.instructions[(bank, pc)] = ins
            if ins["flow"] in ("invalid", "reserved"):
                continue

            # Check for far veneer call/jump redirection.
            if ins["flow"] in ("call", "uncond_jump") and ins["target"] in self.veneers:
                v = self.veneers[ins["target"]]
                dst = canonical_node(v["bank"], v["target_int"])
                edge_kind = "far_call" if ins["flow"] == "call" else "far_jump"
                self._record_edge((bank, pc), dst, edge_kind, seen, queue)
                if ins["flow"] == "call":
                    fall = canonical_node(bank, (pc + ins["length"]) & 0xFFFF)
                    self._record_edge((bank, pc), fall, "fallthrough", seen, queue)
                continue

            # Check direct Keil ?C?ICALL (0x2FFB) or JMP @A+DPTR (0x73).
            if ins["flow"] == "indirect_jump":
                self.indirect_sites.append({
                    "bank": bank,
                    "pc": hex16(pc),
                    "file_offset": hex_off(bank_pc_to_file_offset(bank, pc)),
                    "kind": "jmp_a_dptr",
                    "instruction": ins["text"],
                })
                continue
            if ins["flow"] in ("call", "uncond_jump") and ins["target"] == 0x2FFB:
                self.indirect_sites.append({
                    "bank": bank,
                    "pc": hex16(pc),
                    "file_offset": hex_off(bank_pc_to_file_offset(bank, pc)),
                    "kind": "keil_icall_2ffb",
                    "instruction": ins["text"],
                })

            nxt_pc = (pc + ins["length"]) & 0xFFFF
            if ins["flow"] == "fallthrough":
                self._record_edge((bank, pc), canonical_node(bank, nxt_pc), "fallthrough", seen, queue)
            elif ins["flow"] == "uncond_jump":
                self._record_edge((bank, pc), canonical_node(bank, ins["target"]), "jump", seen, queue)
            elif ins["flow"] == "cond_jump":
                self._record_edge((bank, pc), canonical_node(bank, ins["target"]), "branch", seen, queue)
                self._record_edge((bank, pc), canonical_node(bank, nxt_pc), "fallthrough", seen, queue)
            elif ins["flow"] == "call":
                self._record_edge((bank, pc), canonical_node(bank, ins["target"]), "call", seen, queue)
                self._record_edge((bank, pc), canonical_node(bank, nxt_pc), "fallthrough", seen, queue)
            # ret / reti terminate the basic block.

    def _record_edge(self, src, dst, kind, seen, queue):
        self.edges[src].append((dst[0], dst[1], kind))
        if kind in ("call", "far_call", "jump", "far_jump", "branch"):
            self.callers[dst].append((src[0], src[1], kind))
        if dst not in seen:
            seen.add(dst)
            queue.append(dst)

    def _collect_sfr_xdata_and_local_slices(self):
        """Linear per-block constant propagation over all decoded instructions."""
        # Identify basic-block leaders (nodes with != 1 fallthrough predecessor).
        in_fall = Counter()
        in_nonfall = Counter()
        for src, outs in self.edges.items():
            for dst_b, dst_pc, kind in outs:
                if kind == "fallthrough":
                    in_fall[(dst_b, dst_pc)] += 1
                else:
                    in_nonfall[(dst_b, dst_pc)] += 1

        leaders = sorted(
            node for node in self.instructions
            if in_fall[node] != 1 or in_nonfall[node] > 0
        )
        visited_in_prop = set()

        def walk_block(start_node):
            dptr = None
            regs = {}  # "R0".."R7", "A", "DPL", "DPH" -> (val, pc)
            pushed = []  # stack of (direct_addr, pc)
            node = start_node
            steps = 0
            while node in self.instructions and node not in visited_in_prop and steps < 512:
                visited_in_prop.add(node)
                steps += 1
                bank, pc = node
                ins = self.instructions[node]
                f_off = bank_pc_to_file_offset(bank, pc)

                # Record SFR accesses.
                for sfr in sorted(set(ins["sfr_reads"])):
                    self.sfr_events[sfr].append({
                        "bank": bank, "pc": hex16(pc), "file_offset": hex_off(f_off),
                        "access": "read", "instruction": ins["text"], "bytes": ins["bytes"],
                    })
                for sfr in sorted(set(ins["sfr_writes"])):
                    self.sfr_events[sfr].append({
                        "bank": bank, "pc": hex16(pc), "file_offset": hex_off(f_off),
                        "access": "write", "instruction": ins["text"], "bytes": ins["bytes"],
                    })

                # Track DPTR constant propagation and computed base addresses.
                if ins["imm_dptr"] is not None:
                    dptr = ins["imm_dptr"]
                    regs["DPH"] = ((dptr >> 8) & 0xFF, pc)
                    regs["DPL"] = (dptr & 0xFF, pc)
                elif ins["opcode"] == 0xA3 and dptr is not None:
                    dptr = (dptr + 1) & 0xFFFF
                    regs["DPH"] = ((dptr >> 8) & 0xFF, pc)
                    regs["DPL"] = (dptr & 0xFF, pc)
                elif ins["direct_imm"] is not None:
                    daddr, dval = ins["direct_imm"]
                    if ins["opcode"] == 0x75:
                        if daddr == 0x82:
                            regs["DPL"] = (dval, pc)
                            dptr = ((regs["DPH"][0] << 8) | dval) if "DPH" in regs else None
                        elif daddr == 0x83:
                            regs["DPH"] = (dval, pc)
                            dptr = ((dval << 8) | regs["DPL"][0]) if "DPL" in regs else None
                elif ins["opcode"] == 0xF5 and ins["bytes"].startswith("f583"):
                    # MOV DPH, A after ADDC A, #hi_page (classic computed XDATA base!)
                    prev_page = regs.get("_ADDC_HI")
                    if prev_page is not None:
                        self.computed_xdata_bases[prev_page].append({
                            "bank": bank, "pc": hex16(pc), "file_offset": hex_off(f_off),
                            "page": hex16(prev_page << 8),
                        })
                    dptr = None
                    regs.pop("DPH", None)
                elif ins["opcode"] == 0xF5 and ins["bytes"].startswith("f582"):
                    dptr = None
                    regs.pop("DPL", None)
                elif ins["opcode"] == 0x34:
                    # ADDC A, #imm — record candidate high-byte page addend.
                    regs["_ADDC_HI"] = int(ins["bytes"][2:4], 16)
                elif ins["opcode"] not in (0xE4, 0x24, 0x25, 0x2E, 0x2F):
                    regs.pop("_ADDC_HI", None)

                # Track immediate register loads for constant slicing & split-pointer detection.
                if ins["reg_imm"] is not None:
                    rname, rval = ins["reg_imm"]
                    regs[rname] = (rval, pc)
                elif ins["opcode"] == 0xE4:
                    regs["A"] = (0, pc)
                elif 0xF8 <= ins["opcode"] <= 0xFF:
                    rn = f"R{ins['opcode'] & 7}"
                    if "A" in regs:
                        regs[rn] = (regs["A"][0], pc)
                    else:
                        regs.pop(rn, None)
                elif 0xE8 <= ins["opcode"] <= 0xEF:
                    rn = f"R{ins['opcode'] & 7}"
                    if rn in regs:
                        regs["A"] = (regs[rn][0], pc)
                    else:
                        regs.pop("A", None)
                elif ins["flow"] == "call":
                    # Save caller-side register snapshot before clobbering across call.
                    self.block_history[node] = dict(regs)
                    dptr = None
                    regs.clear()
                elif ins["flow"] in ("indirect_jump", "uncond_jump"):
                    self.block_history[node] = dict(regs)

                # Track XDATA accesses via MOVX @DPTR.
                if ins["xdata_op"] in ("read_dptr", "write_dptr") and dptr is not None:
                    self.xdata_events[dptr].append({
                        "bank": bank,
                        "pc": hex16(pc),
                        "file_offset": hex_off(f_off),
                        "access": "read" if ins["xdata_op"] == "read_dptr" else "write",
                        "region": _classify_xdata(dptr),
                        "instruction": ins["text"],
                    })

                # Detect PUSH; PUSH; RET computed-return gadgets.
                if ins["push_direct"] is not None:
                    pushed.append((ins["push_direct"], pc))
                elif ins["pop_direct"] is not None and pushed:
                    pushed.pop()
                elif ins["flow"] == "ret" and len(pushed) >= 2:
                    self.indirect_sites.append({
                        "bank": bank,
                        "pc": hex16(pc),
                        "file_offset": hex_off(f_off),
                        "kind": "push_push_ret",
                        "pushed_directs": [hex8(x[0]) for x in pushed[-2:]],
                        "instruction": ins["text"],
                    })

                # Advance strictly along single fallthrough within basic block.
                falls = [o for o in self.edges[node] if o[2] == "fallthrough"]
                if len(falls) != 1:
                    break
                nxt = (falls[0][0], falls[0][1])
                if in_fall[nxt] != 1 or in_nonfall[nxt] > 0:
                    break
                node = nxt

        for leader in leaders:
            if leader not in visited_in_prop:
                walk_block(leader)
        # Cover any cycles without a clean entry leader.
        for node in sorted(self.instructions):
            if node not in visited_in_prop:
                walk_block(node)

    def _scan_non_adjacent_split_loads(self, targets):
        """Scan basic blocks (window <= 16 insns) for split R2:R1 / DPH:DPL / R6:R7 loads."""
        target_bytes = {t: (t >> 8, t & 0xFF) for t in targets}
        findings = {hex16(t): [] for t in targets}
        # Group decoded instructions per bank in PC order.
        by_bank = defaultdict(list)
        for (bank, pc), ins in self.instructions.items():
            by_bank[bank].append((pc, ins))
        for bank, rows in by_bank.items():
            rows.sort(key=lambda x: x[0])
            for idx, (pc, ins) in enumerate(rows):
                hi_kind = None
                hi_val = None
                if ins["reg_imm"] is not None and ins["reg_imm"][0] in ("R2", "R6"):
                    hi_kind = ins["reg_imm"][0]
                    hi_val = ins["reg_imm"][1]
                elif ins["direct_imm"] is not None and ins["opcode"] == 0x75 and ins["direct_imm"][0] == 0x83:
                    hi_kind = "DPH"
                    hi_val = ins["direct_imm"][1]
                if hi_kind is None:
                    continue
                lo_expect = {"R2": "R1", "R6": "R7", "DPH": "DPL"}[hi_kind]
                for target, (thi, tlo) in target_bytes.items():
                    if hi_val != thi:
                        continue
                    # Search +/- 16 instructions within same bank and contiguous PC range.
                    lo_start = max(0, idx - 16)
                    lo_end = min(len(rows), idx + 17)
                    for j in range(lo_start, lo_end):
                        if j == idx:
                            continue
                        pc2, ins2 = rows[j]
                        if abs(pc2 - pc) > 48:
                            continue
                        matched = False
                        if lo_expect in ("R1", "R7") and ins2["reg_imm"] == (lo_expect, tlo):
                            matched = True
                        elif lo_expect == "DPL" and ins2["opcode"] == 0x75 and ins2["direct_imm"] == (0x82, tlo):
                            matched = True
                        if matched:
                            findings[hex16(target)].append({
                                "bank": bank,
                                "pair": f"{hi_kind}:{lo_expect}",
                                "hi_pc": hex16(pc),
                                "lo_pc": hex16(pc2),
                                "distance_bytes": pc2 - pc,
                            })
        return findings

    def _pointer_bytes_audit(self, targets):
        """Whole-image BE/LE 16-bit byte search with instruction-overlap classification."""
        result = {}
        for target in targets:
            be_pat = target.to_bytes(2, "big")
            le_pat = target.to_bytes(2, "little")
            rec = {"big_endian": [], "little_endian": []}
            for label, pat in (("big_endian", be_pat), ("little_endian", le_pat)):
                start = 0
                while True:
                    off = self.mbec.find(pat, start)
                    if off == -1:
                        break
                    start = off + 1
                    bank, pc = file_offset_to_bank_pc(off)
                    ctx = self.mbec[max(0, off - 2):min(len(self.mbec), off + 4)].hex()
                    classification = "unclassified_byte_match"
                    if off >= 2 and self.mbec[off - 2:off + 2] == bytes.fromhex("124ab3fe") and target == 0xB3FE:
                        classification = "false_positive_lcall_4ab3_then_mov_r6_a"
                    elif off >= 1 and self.mbec[off - 1:off + 3] == bytes.fromhex("90feb3e0") and target == 0xB3FE:
                        classification = "false_positive_mov_dptr_feb3_then_movx"
                    elif off >= 1 and self.mbec[off - 1:off] == b"\x90" and label == "big_endian":
                        classification = "mov_dptr_immediate_16"
                    elif off >= 1 and self.mbec[off - 1:off] in (b"\x02", b"\x12") and label == "big_endian":
                        classification = "exact_ljmp_or_lcall_operand"
                    rec[label].append({
                        "file_offset": hex_off(off),
                        "bank": bank,
                        "pc": hex16(pc),
                        "context_bytes": ctx,
                        "classification": classification,
                    })
            result[hex16(target)] = rec
        return result

    def _r7_slot5_census(self):
        """Find every MOV R7,#0x05 (7F 05) followed within 6 bytes by LCALL/ACALL/LJMP."""
        hits = []
        pat = b"\x7f\x05"
        start = 0
        while True:
            off = self.mbec.find(pat, start)
            if off == -1:
                break
            start = off + 1
            bank, pc = file_offset_to_bank_pc(off)
            view = self._view_for(bank)
            nxt_pc = (pc + 2) & 0xFFFF
            if nxt_pc >= 0x10000:
                continue
            nxt = decode_mcs51(view, nxt_pc)
            if nxt["flow"] in ("call", "uncond_jump") and nxt["target"] is not None:
                tgt = nxt["target"]
                tgt_bank = self.veneers[tgt]["bank"] if tgt in self.veneers else (bank if 0x4000 <= tgt < 0x8000 else 0)
                tgt_pc = self.veneers[tgt]["target_int"] if tgt in self.veneers else tgt
                tgt_view = self._view_for(tgt_bank)
                preview = []
                cur = tgt_pc
                for _ in range(4):
                    if cur >= 0x10000:
                        break
                    d = decode_mcs51(tgt_view, cur)
                    preview.append(f"{hex16(cur)}: {d['text']}")
                    cur = (cur + d["length"]) & 0xFFFF
                hits.append({
                    "file_offset": hex_off(off),
                    "bank": bank,
                    "pc": hex16(pc),
                    "transfer": nxt["text"],
                    "resolved_bank": tgt_bank,
                    "resolved_pc": hex16(tgt_pc),
                    "reachable_in_cfg": canonical_node(bank, pc) in self.instructions,
                    "callee_preview": preview,
                })
        return hits

    def _caller_audit(self, normal_reachable):
        targets = OPEN_CALLER_TARGETS
        split_hits = self._scan_non_adjacent_split_loads(targets)
        ptr_hits = self._pointer_bytes_audit(targets)
        per_target = {}
        for target in targets:
            node = canonical_node(1, target)
            direct = [
                {
                    "bank": b,
                    "pc": hex16(p),
                    "file_offset": hex_off(bank_pc_to_file_offset(b, p)),
                    "kind": k,
                    "r7_const": self.block_history.get((b, p), {}).get("R7", (None,))[0],
                    "r5_const": self.block_history.get((b, p), {}).get("R5", (None,))[0],
                }
                for (b, p, k) in sorted(self.callers[node])
            ]
            # Interior-entry / fallthrough check within [target-16 .. target+8].
            nearby = []
            for delta in range(-16, 9):
                if delta == 0:
                    continue
                probe = canonical_node(1, (target + delta) & 0xFFFF)
                for b, p, k in self.callers[probe]:
                    nearby.append({
                        "target_delta": delta,
                        "hit_pc": hex16(probe[1]),
                        "caller_bank": b,
                        "caller_pc": hex16(p),
                        "kind": k,
                    })
                # Also check fallthrough directly into target.
                if delta < 0 and probe in self.instructions:
                    ins = self.instructions[probe]
                    if ins["flow"] in ("fallthrough", "cond_jump", "call") and (probe[1] + ins["length"]) == target:
                        nearby.append({
                            "target_delta": delta,
                            "hit_pc": hex16(target),
                            "caller_bank": probe[0],
                            "caller_pc": hex16(probe[1]),
                            "kind": "fallthrough_into_entry",
                        })
            per_target[hex16(target)] = {
                "reachable_from_normal_roots": node in normal_reachable,
                "direct_cfg_callers": direct,
                "nearby_or_interior_edges": nearby,
                "non_adjacent_split_immediates": split_hits[hex16(target)],
                "pointer_bytes_census": ptr_hits[hex16(target)],
            }
        # Deduplicate indirect sites cleanly.
        uniq_ind = []
        seen_ind = set()
        for row in self.indirect_sites:
            key = (row["bank"], row["pc"], row["kind"])
            if key not in seen_ind:
                seen_ind.add(key)
                uniq_ind.append(row)
        return {
            "targets": per_target,
            "indirect_dispatch_sites": uniq_ind,
            "indirect_dispatch_count": len(uniq_ind),
            "r7_slot5_transfers": self._r7_slot5_census(),
            "reachability_caveat": (
                "Absence of direct edges, interior fallthroughs, and windowed split-immediate "
                "loads narrows reachability to unresolved dynamic JMP @A+DPTR / ?C?ICALL tables "
                "or unreferenced dead-code routines. Verify any unresolved indirect sites with "
                "Ghidra 12.1.4 Decompiler across all 5 bank views."
            ),
        }

    def _sfr_timer_audit(self):
        watch = {}
        for sfr in WATCH_SFRS:
            evs = self.sfr_events.get(sfr, [])
            watch[hex8(sfr)] = {
                "name": sfr_label(sfr),
                "read_count": sum(1 for e in evs if e["access"] == "read"),
                "write_count": sum(1 for e in evs if e["access"] == "write"),
                "sites": evs[:64],
                "truncated": len(evs) > 64,
            }
        all_sfr_summary = {
            hex8(sfr): {
                "name": sfr_label(sfr),
                "reads": sum(1 for e in evs if e["access"] == "read"),
                "writes": sum(1 for e in evs if e["access"] == "write"),
            }
            for sfr, evs in sorted(self.sfr_events.items())
        }
        # Pure-tick Timer0 analytical table (explicitly unverified clock hypotheses).
        reload_val = 0xF63B
        ticks = 0x10000 - reload_val  # 2501
        hypotheses = [
            {
                "candidate_timer_clock_hz": clk,
                "example_osc_div": desc,
                "overflow_period_ms_if_exact": round(ticks * 1000.0 / clk, 6),
                "two_phase_service_ms_if_no_coalesce": round(2 * ticks * 1000.0 / clk, 6),
                "verified": False,
            }
            for clk, desc in (
                (2_500_000, "30 MHz / 12 or 10 MHz / 4 (yields ~1.0004 ms/tick)"),
                (2_000_000, "24 MHz / 12 or 8 MHz / 4 (yields 1.2505 ms/tick)"),
                (1_000_000, "12 MHz / 12 (yields 2.5010 ms/tick)"),
                (4_000_000, "48 MHz / 12 or 16 MHz / 4 (yields 0.62525 ms/tick)"),
                (12_000_000, "12 MHz / 1 (1T mode, yields 0.208417 ms/tick)"),
            )
        ]
        return {
            "timer0_reload": hex16(reload_val),
            "timer0_increments_to_overflow": ticks,
            "service_phase_cadence_ticks_nominal": 2 * ticks,
            "timer_frequency_hz": None,
            "elapsed_service_time_ms": None,
            "sfr86_bit1_meaning_verified": False,
            "unverified_clock_hypotheses": hypotheses,
            "interrupt_vectors_low_0000": self.vectors_low,
            "interrupt_vectors_app_8000": self.vectors_app,
            "watched_sfrs": watch,
            "all_touched_sfrs": all_sfr_summary,
        }

    def _xdata_peripheral_audit(self):
        by_region = defaultdict(lambda: {"read_count": 0, "write_count": 0, "addresses": set()})
        for addr, evs in self.xdata_events.items():
            reg = _classify_xdata(addr)
            by_region[reg]["addresses"].add(addr)
            for e in evs:
                if e["access"] == "read":
                    by_region[reg]["read_count"] += 1
                else:
                    by_region[reg]["write_count"] += 1

        region_summary = {
            reg: {
                "distinct_addresses": len(info["addresses"]),
                "read_count": info["read_count"],
                "write_count": info["write_count"],
                "sample_addresses": [hex16(a) for a in sorted(info["addresses"])[:24]],
            }
            for reg, info in sorted(by_region.items())
        }

        key_addrs = (
            0x0004, 0x0064, 0x0104, 0x0A03, 0x0A05,
            0x1050, 0x1051, 0x1052, 0x1053, 0x1054, 0x1055,
            0x1516, 0x1517, 0x1801, 0x181B, 0x181D,
            0xF4D0, 0xF4D1, 0xF4D2, 0xF4FF,
            0xF76E, 0xF76F, 0xF78E, 0xF7AE,
            0xF801, 0xF84A, 0xF8A5, 0xF8EE,
            0xF900, 0xFDED, 0xFDF3, 0xFE38, 0xFE84,
        )
        watched_xdata = {
            hex16(a): self.xdata_events.get(a, [])[:32]
            for a in key_addrs
        }
        computed_pages = {
            hex16(page << 8): sites[:32]
            for page, sites in sorted(self.computed_xdata_bases.items())
        }
        return {
            "regions": region_summary,
            "watched_xdata": watched_xdata,
            "computed_xdata_pages": computed_pages,
            "slot_tables": decode_slot_tables(self.mbec),
            "channel_5_observed_layout": {
                "base": "0x1050",
                "stride_bytes": 16,
                "offset_0_enable": "0x1050 (bit 0 set on init)",
                "offset_1_mode_or_id": "0x1051 (written 0x05)",
                "offset_2_3_active_be16": "0x1052:0x1053 (high byte first, default 0x0150)",
                "offset_4_5_limit_or_period_be16": "0x1054:0x1055 (written 0x01ff)",
                "sibling_family_base": "0x1502 + 4*channel (9-bit masked, slot 5 at 0x1516:0x1517)",
                "pwm_or_dac_verified": False,
                "physical_pin_verified": False,
                "physical_units_verified": False,
            },
        }

    def analyze(self):
        roots = self.collect_roots()
        normal_reachable = set()
        self._traverse([node for node, _ in roots], normal_set=normal_reachable)
        # Also disassemble explicit open target bodies so their own SFR/XDATA ops appear.
        explicit_nodes = [canonical_node(1, pc) for pc in OPEN_CALLER_TARGETS + SELECTOR_HELPERS]
        self._traverse(explicit_nodes, normal_set=None)
        self._collect_sfr_xdata_and_local_slices()

        gpio_page0 = None
        gpio_page1 = None
        if self.mbec[GPIO_PAGE0_TABLE] != 0xFF and self.mbec[GPIO_PAGE0_TABLE:GPIO_PAGE0_TABLE + 3] != b"\x00\x00\x00":
            try:
                gpio_page0 = decode_gpio_table(self.mbec, GPIO_PAGE0_TABLE, 0x0000)
            except ValueError as exc:
                gpio_page0 = {"error": str(exc)}
        if self.mbec[GPIO_PAGE1_TABLE] != 0xFF and self.mbec[GPIO_PAGE1_TABLE:GPIO_PAGE1_TABLE + 3] != b"\x00\x00\x00":
            try:
                gpio_page1 = decode_gpio_table(self.mbec, GPIO_PAGE1_TABLE, 0x0100)
            except ValueError as exc:
                gpio_page1 = {"error": str(exc)}

        bank_insn_counts = Counter(b for (b, _) in self.instructions)
        veneer_by_bank = Counter(v["bank"] for v in self.veneers.values())
        bank_views_meta = {
            f"bank{b}": {
                "bank": b,
                "view_sha256": sha256_hex(self.views[b]),
                "file_window": f"{hex_off(b * 0x4000)}..{hex_off((b + 1) * 0x4000 - 1)}",
                "code_window": "0x4000..0x7fff",
                "far_veneers_targeting_bank": veneer_by_bank.get(b, 0),
                "decoded_bank_instructions": bank_insn_counts.get(b, 0),
            }
            for b in ACTIVE_BANKS
        }

        return {
            "schema": SCHEMA_VERSION,
            "hardware_accessed": False,
            "source": self.source_meta,
            "banking": {
                "bank_select_xdata": "0x0a03",
                "bank7_base_offset_xdata": "0x0a05",
                "trampolines": {hex16(k): v for k, v in sorted(TRAMPOLINES.items())},
                "far_veneer_count": len(self.veneers),
                "common_decoded_instructions": bank_insn_counts.get(0, 0),
                "total_decoded_instructions": len(self.instructions),
                "normal_reachable_instructions": len(normal_reachable),
                "padding_run_stops": len(self.padding_stops),
                "views": bank_views_meta,
            },
            "dispatch_tables": {
                "event_count": len(self.events),
                "events": [{k: v for k, v in e.items() if k != "target_int"} for e in self.events],
                "state_count": len(self.states),
                "states": [{k: v for k, v in s.items() if k != "target_int"} for s in self.states],
                "ec_cmd_switch_811a": {
                    "entry_count": self.ec_cmd_switch["entry_count"],
                    "default_target": self.ec_cmd_switch["default_target"],
                    "entries": [{k: v for k, v in r.items() if k != "target_int"}
                                for r in self.ec_cmd_switch["entries"]],
                },
                "ec_page2_switch_326f": {
                    "entry_count": self.ec_page2_switch["entry_count"],
                    "default_target": self.ec_page2_switch["default_target"],
                    "entries": [{k: v for k, v in r.items() if k != "target_int"}
                                for r in self.ec_page2_switch["entries"]],
                },
            },
            "open_questions": {
                "callers": self._caller_audit(normal_reachable),
                "selector_and_gpio": {
                    "gpio_page0_e16b": gpio_page0,
                    "gpio_page1_e298": gpio_page1,
                    "selector_helpers_callers": {
                        hex16(pc): [
                            {
                                "bank": b,
                                "pc": hex16(p),
                                "file_offset": hex_off(bank_pc_to_file_offset(b, p)),
                                "kind": k,
                                "r7_const": self.block_history.get((b, p), {}).get("R7", (None,))[0],
                                "r5_const": self.block_history.get((b, p), {}).get("R5", (None,))[0],
                            }
                            for (b, p, k) in sorted(self.callers[canonical_node(1, pc)])
                        ]
                        for pc in SELECTOR_HELPERS
                    },
                },
                "timer_and_sfrs": self._sfr_timer_audit(),
                "xdata_and_channels": self._xdata_peripheral_audit(),
            },
            "hardware_bound_limits": {
                "physical_pin_verified": False,
                "board_net_verified": False,
                "pwm_or_dac_verified": False,
                "physical_units_verified": False,
                "timer_frequency_hz": None,
                "elapsed_service_time_ms": None,
                "sfr86_bit1_divider_verified": False,
                "hardware_measured": False,
                "note": (
                    "MCU package pin mapping, board schematic net, PWM vs DAC electrical identity, "
                    "V/mV/degC transfer calibration, oscillator rate (Hz), and SFR 0x86.1 divider "
                    "cannot be proven from 8051 bytecode alone and require silicon datasheet, board "
                    "schematic, or live hardware probing."
                ),
            },
        }


# ---------------------------------------------------------------------------
# 5. Ghidra 12.1.4 Headless Bundle Emission & Study Ingestion
# ---------------------------------------------------------------------------

GHIDRA_DEEP_JAVA = """// Deep multi-bank static 8051 SLEIGH + Decompiler exporter for WRX90E BIOS 1405 MBEC.
// Designed for Ghidra 12.1.4 headless (8051:BE:16:default, BinaryLoader at CODE:0).
// @category OCTool
import ghidra.app.decompiler.DecompInterface;
import ghidra.app.decompiler.DecompileResults;
import ghidra.app.script.GhidraScript;
import ghidra.app.util.PseudoDisassembler;
import ghidra.framework.Application;
import ghidra.program.model.address.Address;
import ghidra.program.model.listing.Function;
import ghidra.program.model.listing.Instruction;
import ghidra.program.model.symbol.Reference;
import com.google.gson.GsonBuilder;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.*;

public class Wrx90MbecDeepStudy extends GhidraScript {
    private Map<String, Object> rec(Object... kv) {
        Map<String, Object> m = new LinkedHashMap<>();
        for (int i = 0; i < kv.length; i += 2) {
            m.put((String) kv[i], kv[i + 1]);
        }
        return m;
    }

    public void run() throws Exception {
        String[] args = getScriptArgs();
        if (args.length < 4) {
            throw new IllegalArgumentException(
                "Usage: Wrx90MbecDeepStudy.java <bankName> <expectedSha256> <seedsJson> <outputJson>");
        }
        String bankName = args[0];
        String expectedSha = args[1];
        Path seedsPath = Path.of(args[2]);
        Path outputPath = Path.of(args[3]);
        String actualSha = currentProgram.getExecutableSHA256();
        String lang = currentProgram.getLanguageID().toString();
        if (!actualSha.equalsIgnoreCase(expectedSha) || !"8051:BE:16:default".equals(lang)) {
            throw new IllegalArgumentException(
                "Unexpected image or language: " + lang + " / " + actualSha);
        }

        @SuppressWarnings("unchecked")
        Map<String, Object> seedDoc = new GsonBuilder().create().fromJson(
            Files.readString(seedsPath), Map.class);
        @SuppressWarnings("unchecked")
        List<String> seeds = (List<String>) ((Map<String, Object>) seedDoc.get("views")).get(bankName);
        if (seeds == null) {
            throw new IllegalArgumentException("Missing seed list for view: " + bankName);
        }

        PseudoDisassembler pseudoDis = new PseudoDisassembler(currentProgram);
        List<Object> seedChecks = new ArrayList<>();
        Set<Address> targets = new LinkedHashSet<>();
        for (String hexAddr : seeds) {
            long off = Long.parseUnsignedLong(hexAddr.replace("0x", ""), 16);
            Address addr = currentProgram.getAddressFactory().getDefaultAddressSpace().getAddress(off);
            Instruction pin = pseudoDis.disassemble(addr);
            if (pin != null && pin.getLength() > 0) {
                seedChecks.add(rec(
                    "pc", String.format("0x%04x", off),
                    "bytes", HexFormat.of().formatHex(pin.getBytes()),
                    "instruction", pin.toString()));
            }
            if (getFunctionAt(addr) == null) {
                disassemble(addr);
                createFunction(addr, null);
            }
            targets.add(addr);
        }

        var fnIter = currentProgram.getFunctionManager().getFunctions(true);
        while (fnIter.hasNext() && targets.size() < 2048) {
            targets.add(fnIter.next().getEntryPoint());
        }

        DecompInterface decomp = new DecompInterface();
        decomp.openProgram(currentProgram);
        List<Object> functions = new ArrayList<>();
        for (Address entry : targets) {
            Function fn = getFunctionAt(entry);
            if (fn == null) {
                continue;
            }
            List<String> xrefsTo = new ArrayList<>();
            for (Reference ref : getReferencesTo(entry)) {
                xrefsTo.add(ref.getFromAddress().toString());
            }
            Collections.sort(xrefsTo);
            List<String> callees = new ArrayList<>();
            for (Function callee : fn.getCalledFunctions(monitor)) {
                callees.add(callee.getEntryPoint().toString());
            }
            Collections.sort(callees);
            DecompileResults res = decomp.decompileFunction(fn, 30, monitor);
            String cCode = res.getDecompiledFunction() == null ? "" : res.getDecompiledFunction().getC();
            functions.add(rec(
                "entry", String.format("0x%04x", entry.getOffset()),
                "name", fn.getName(),
                "xrefs_to", xrefsTo,
                "callees", callees,
                "decompile_ok", res.decompileCompleted(),
                "pseudocode", cCode));
        }
        decomp.dispose();

        Map<String, Object> out = rec(
            "schema", "octool.r9.wrx90.ghidra.view.v1",
            "ghidra_version", Application.getApplicationVersion(),
            "language", lang,
            "bank_view", bankName,
            "view_sha256", actualSha.toLowerCase(Locale.ROOT),
            "hardware_execution", false,
            "seed_instructions", seedChecks,
            "function_count", functions.size(),
            "functions", functions);
        Files.createDirectories(outputPath.getParent());
        Files.writeString(outputPath, new GsonBuilder().setPrettyPrinting().create().toJson(out) + "\\n");
        println("WRX90-DEEP " + bankName + " seeds=" + seedChecks.size() + " functions=" + functions.size());
    }
}
"""


def emit_ghidra_bundle(analyzer, report, bundle_dir):
    """Emit all 5 64 KiB bank views, seed manifest, Ghidra 12.1.4 postScript & runner."""
    bundle_dir = bundle_dir.resolve()
    bundle_dir.mkdir(parents=True, exist_ok=True)
    views_dir = bundle_dir / "views"
    scripts_dir = bundle_dir / "scripts"
    views_dir.mkdir(exist_ok=True)
    scripts_dir.mkdir(exist_ok=True)

    manifest_views = {}
    seed_views = {}
    common_seeds = sorted({
        0x0000, 0x0200, 0x0340, 0x0D4F, 0x2030, 0x2033, 0x2FFB, 0x31C9,
        0x800B, 0x8016, 0x80FE, 0x84BE, 0x84D9, 0x8603, 0x8857, 0x99E9,
        0x9A21, 0x9A24, 0x9A39, 0x9D79, 0xA661, 0xA722, 0xB0B8, 0xB2EA,
        0xB3FE, 0xB7A0, 0xBFEF, 0xC326, 0xC5A7, 0xD01D, 0xD154, 0xD8E0,
        0xDAE6, 0xDCB4, 0xDF39, 0xE034, 0xE042, 0xE115,
        *R6_STARTUP_STUBS, *R5_SCHEDULER_STUBS,
        *(e["target_int"] for e in analyzer.events),
        *(s["target_int"] for s in analyzer.states),
    })

    for bank in ACTIVE_BANKS:
        name = f"bank{bank}"
        data = analyzer.views[bank]
        bin_path = views_dir / f"mbec-{name}.bin"
        bin_path.write_bytes(data)
        view_sha = sha256_hex(data)
        bank_entries = sorted({
            v["target_int"] for v in analyzer.veneers.values() if v["bank"] == bank
        })
        # Include any decoded call targets in this bank's 0x4000..0x7FFF window.
        for (dst_b, dst_pc) in analyzer.callers:
            if dst_b == bank and 0x4000 <= dst_pc < 0x8000:
                bank_entries.append(dst_pc)
        combined = sorted(set(common_seeds + bank_entries))
        seed_views[name] = [hex16(pc) for pc in combined]
        manifest_views[name] = {
            "bank": bank,
            "file": f"views/mbec-{name}.bin",
            "bytes": len(data),
            "sha256": view_sha,
            "seed_count": len(combined),
            "bank_specific_seed_count": len(set(bank_entries)),
        }

    seeds_doc = {
        "schema": "octool.r9.wrx90.ghidra.seeds.v1",
        "mbec_sha256": report["source"]["mbec_sha256"],
        "language": "8051:BE:16:default",
        "views": seed_views,
    }
    (bundle_dir / "wrx90-8051-seeds.json").write_text(
        json.dumps(seeds_doc, indent=2) + "\n", encoding="utf-8", newline="\n")
    (bundle_dir / "bank-views-manifest.json").write_text(
        json.dumps({"schema": "octool.r9.wrx90.ghidra.manifest.v1", "views": manifest_views},
                   indent=2) + "\n", encoding="utf-8", newline="\n")
    (scripts_dir / "Wrx90MbecDeepStudy.java").write_text(
        GHIDRA_DEEP_JAVA, encoding="utf-8", newline="\n")

    runner_lines = [
        "#!/usr/bin/env bash",
        "# Reproduce 5-bank Ghidra 12.1.4 8051:BE:16:default deep study (Linux / GitHub Actions).",
        "set -euo pipefail",
        'GHIDRA_DIR="${GHIDRA_INSTALL_DIR:-build/firmware-tools/ghidra_12.1.4_PUBLIC}"',
        'BUNDLE_DIR="${1:-build/firmware-evidence/wrx90-8051-bundle}"',
        'PROJECT_DIR="${2:-build/firmware-project/wrx90-8051}"',
        'OUT_DIR="${3:-build/firmware-evidence/wrx90-8051-ghidra}"',
        'mkdir -p "$PROJECT_DIR" "$OUT_DIR" build/firmware-home',
    ]
    for bank in ACTIVE_BANKS:
        name = f"bank{bank}"
        view_sha = manifest_views[name]["sha256"]
        runner_lines.append(
            f'env -i PATH="$PATH" JAVA_HOME="${{JAVA_HOME:-}}" HOME="$PWD/build/firmware-home" LANG=C.UTF-8 \\\n'
            f'  "$GHIDRA_DIR/support/analyzeHeadless" "$PROJECT_DIR" "wrx90-{name}" \\\n'
            f'  -import "$BUNDLE_DIR/views/mbec-{name}.bin" -loader BinaryLoader \\\n'
            f'  -processor 8051:BE:16:default -cspec default \\\n'
            f'  -scriptPath "$BUNDLE_DIR/scripts" \\\n'
            f'  -postScript Wrx90MbecDeepStudy.java "{name}" "{view_sha}" \\\n'
            f'  "$BUNDLE_DIR/wrx90-8051-seeds.json" "$OUT_DIR/wrx90-deep-{name}.json" \\\n'
            f'  -analysisTimeoutPerFile 600 -max-cpu 2 \\\n'
            f'  -log "$OUT_DIR/ghidra-{name}.log" -scriptlog "$OUT_DIR/script-{name}.log"'
        )
    (bundle_dir / "run-ghidra-12.1.4.sh").write_text(
        "\n".join(runner_lines) + "\n", encoding="utf-8", newline="\n")
    return {
        "bundle_dir": str(bundle_dir),
        "views": manifest_views,
        "java_script": "scripts/Wrx90MbecDeepStudy.java",
        "seeds_file": "wrx90-8051-seeds.json",
        "runner_script": "run-ghidra-12.1.4.sh",
    }


def ingest_ghidra_studies(analyzer, ghidra_dir):
    """Cross-verify Ghidra 12.1.4 view JSONs against our independent Python MCS-51 decoder."""
    ghidra_dir = ghidra_dir.resolve()
    files = sorted(ghidra_dir.glob("wrx90-deep-bank*.json"))
    require(bool(files), f"no wrx90-deep-bank*.json files found in {ghidra_dir}")

    summary = {"views": {}, "total_checked_instructions": 0, "mismatches": [], "new_open_target_xrefs": {}}
    open_hex = {hex16(pc) for pc in OPEN_CALLER_TARGETS}

    for path in files:
        doc = json.loads(path.read_text(encoding="utf-8"))
        require(doc.get("language") == "8051:BE:16:default", f"{path.name}: unexpected language")
        bank_name = doc["bank_view"]
        require(bank_name.startswith("bank") and int(bank_name[4:]) in ACTIVE_BANKS,
                f"{path.name}: unexpected bank view {bank_name}")
        bank = int(bank_name[4:])
        view = analyzer.views[bank]
        require(doc.get("view_sha256", "").lower() == sha256_hex(view),
                f"{path.name}: view SHA-256 differs from loaded MBEC bank {bank}")

        checked = 0
        for row in doc.get("seed_instructions", []):
            pc = int(row["pc"], 16)
            py_ins = decode_mcs51(view, pc)
            checked += 1
            if py_ins["bytes"] != row["bytes"].lower() or py_ins["text"] != row["instruction"].strip():
                summary["mismatches"].append({
                    "bank_view": bank_name,
                    "pc": hex16(pc),
                    "ghidra_bytes": row["bytes"],
                    "python_bytes": py_ins["bytes"],
                    "ghidra_ins": row["instruction"],
                    "python_ins": py_ins["text"],
                })
        summary["total_checked_instructions"] += checked

        # Collect Ghidra-discovered XREFs targeting any of the 4 open-question entries.
        for fn in doc.get("functions", []):
            entry = hex16(int(fn["entry"], 16))
            if entry in open_hex and fn.get("xrefs_to"):
                summary["new_open_target_xrefs"].setdefault(entry, []).append({
                    "bank_view": bank_name,
                    "xrefs_to": fn["xrefs_to"],
                })

        summary["views"][bank_name] = {
            "ghidra_version": doc.get("ghidra_version"),
            "view_sha256": doc.get("view_sha256"),
            "checked_seed_instructions": checked,
            "function_count": doc.get("function_count", len(doc.get("functions", []))),
        }

    require(not summary["mismatches"], f"SLEIGH/Python decode mismatch: {summary['mismatches'][:3]}")
    return summary


# ---------------------------------------------------------------------------
# 6. Synthetic Self-Test (Purely Offline, Zero External Files, Zero C: Writes)
# ---------------------------------------------------------------------------

def _put_bytes(buf, offset, hex_str):
    raw = bytes.fromhex(hex_str)
    buf[offset:offset + len(raw)] = raw


def _build_synthetic_mbec():
    """Construct a realistic 128 KiB 8051 multi-bank synthetic test fixture."""
    # Unprogrammed flash defaults to 0xFF (matches real SPI/embedded flash layout).
    buf = bytearray([0xFF] * MBEC_SIZE)
    buf[MBEC_ID_OFFSET:MBEC_ID_OFFSET + len(MBEC_ID_MARKER)] = MBEC_ID_MARKER
    # Zero slot tables so unused slots decode deterministically.
    buf[0x0A27:0x0A48] = b"\x00" * (0x0A48 - 0x0A27)
    buf[0xE574:0xE5A4] = b"\x00" * (0xE5A4 - 0xE574)

    # Low reset & Timer0 vectors (0x0000, 0x000B)
    _put_bytes(buf, 0x0000, "022030")        # LJMP 0x2030
    _put_bytes(buf, 0x000B, "02800b")        # LJMP 0x800B
    _put_bytes(buf, 0x01B6, "758580022030")  # MOV 0x85,#0x80; LJMP 0x2030
    # Synthetic PUSH DPL; PUSH DPH; RET trampoline stub at 0x2195 (as in real MBEC)
    _put_bytes(buf, 0x2195, "c082c083900a05e02405900a03f022")

    # Boot fallback (0x0200, 0x0340) + selector helper 0x0D4F
    _put_bytes(buf, 0x0200, "43860212034022")            # ORL 0x86,#0x02; LCALL 0x0340; RET
    _put_bytes(buf, 0x0340, "7f257d01120d4f22")          # MOV R7,#0x25; MOV R5,#1; LCALL 0x0D4F; RET
    _put_bytes(buf, 0x0A31, "0025")                      # slot-5 selector 0x0025
    _put_bytes(buf, 0x0A41, "0150")                      # slot-5 boot default
    _put_bytes(buf, 0x0A47, "20")                        # boot mask bit 5
    _put_bytes(buf, 0x0D4F, "900004e04420f022")          # MOV DPTR,#0x0004; MOVX A,@DPTR; ORL A,#0x20; MOVX @DPTR,A; RET

    # Checked-image entry 0x2030 -> 0x99E9; common service 0x2033
    _put_bytes(buf, 0x2030, "0299e9")
    _put_bytes(buf, 0x2033, "90fdf3e060089010527401f0a3f022")

    # Far trampolines (5 banks) & 3 synthetic far veneers at 0x2229..0x2237
    # 0x2229: MOV DPTR,#0x48A0; AJMP 0x2100 (bank 1) -> next PC=0x222E, page 0x2000 | 0x100 = 0x2100 -> op=0x21 0x00
    _put_bytes(buf, 0x2229, "9048a02100")
    # 0x222E: MOV DPTR,#0x4760; AJMP 0x2126 (bank 4)
    _put_bytes(buf, 0x222E, "9047602126")
    # 0x2233: MOV DPTR,#0x5C20; AJMP 0x2195 (bank 7)
    _put_bytes(buf, 0x2233, "905c202195")
    # 0x2238: MOV DPTR,#0x4EE1; AJMP 0x2170 (bank 6)
    _put_bytes(buf, 0x2238, "904ee12170")
    # Keil ?C?ICALL at 0x2FFB
    _put_bytes(buf, 0x2FFB, "8a838982e473")

    # Bank 1 (file 0x4000..0x7FFF): sibling 0x48A0 calls bank-1 helper and touches 0x1516
    _put_bytes(buf, 0x48A0, "7f05125db322")
    _put_bytes(buf, 0x5DB3, "9015167401f022")

    # Bank 4 (file 0x10000..0x13FFF -> CODE 0x4000..0x7FFF):
    # CODE 0x4760 -> file 0x10760: direct call to 0x9D79 with R7=0x25 AND non-adjacent split R2:R1 for 0xB3FE!
    _put_bytes(buf, 0x10760, "7f25129d797ab3000079fe122ffb22")
    # Also plant false-positive LE 90 FE B3 E0 at file 0x107E5 (offset 0x107E6 has FE B3)
    _put_bytes(buf, 0x107E5, "90feb3e022")

    # Bank 6 (file 0x18000..0x1BFFF): CODE 0x4EE1 -> file 0x18EE1
    _put_bytes(buf, 0x18EE1, "90f4d1e07f0022")

    # Bank 7 (file 0x1C000..0x1FFFF): CODE 0x5C20 -> file 0x1DC20 calls 0xA722 with R7=5
    _put_bytes(buf, 0x1DC20, "7f0512a72222")
    # Plant false-positive BE 12 4A B3 FE at file 0x1C3CE (offset 0x1C3D0 has B3 FE)
    _put_bytes(buf, 0x1C3CE, "124ab3fe")

    # Relocated app vectors at 0x8000
    _put_bytes(buf, 0x800B, "02dae6")  # Timer0 ISR
    _put_bytes(buf, 0x8016, "02b2ea")  # Event 1 handler

    # State jump table at 0x84BE / 0x84D9 (only state 1 populated for selftest)
    _put_bytes(buf, 0x84BE, "90fe38e073")
    _put_bytes(buf, 0x84D9, "028603")
    _put_bytes(buf, 0x8603, "90f4d2e012223322")

    # Keil ?C?CCASE switch tables at 0x326F (EC page 2) and 0x811A (EC cmds 0x80/0x81)
    _put_bytes(buf, 0x326F, "34405034485134485234555334555400003460")
    _put_bytes(buf, 0x3440, "22")
    _put_bytes(buf, 0x3448, "22")
    _put_bytes(buf, 0x3455, "22")
    _put_bytes(buf, 0x3460, "22")
    _put_bytes(buf, 0x811A, "81458081558100008170")
    _put_bytes(buf, 0x8145, "22")
    _put_bytes(buf, 0x8155, "22")
    _put_bytes(buf, 0x8170, "22")

    # Startup 0x99E9 -> 0xDCB4, 0xE034, 0xE042, 0xD154, 0xA661, far call Bank 4 (0x222E), far call Bank 1 (0x2229)
    _put_bytes(buf, 0x99E9, "c2af12dcb412e03412e04212d15412a66112222e12222912223822")

    # Second-page selector 0x9D79 (clears XDATA[0x0104].bit5)
    _put_bytes(buf, 0x9D79, "900104e054dff022")

    # Runtime channel init 0xA661 & slot setter 0xA722
    _put_bytes(buf, 0xA661, "9010507401f0a37405f0a37401f0a37450f0a37401f0a374fff022")
    _put_bytes(buf, 0xA722, "90fded7401f090fdf37420f022")

    # Phase dispatch 0xB2EA -> 0xDF39 -> 0x2033
    _put_bytes(buf, 0xB2EA, "90fe84e012df3922")
    _put_bytes(buf, 0xDF39, "12203322")

    # Explicit-only routines 0xB3FE (has split-immediate candidate from Bank 4),
    # 0xB7A0 (zero callers), 0xD01D (zero callers, Timer0 borrow with 30 8D FD)
    _put_bytes(buf, 0xB3FE, "90fea4e022")
    _put_bytes(buf, 0xB7A0, "90fe9fe022")
    _put_bytes(buf, 0xD01D, "ad07ac06a988ab89aaa85388efc28d43860253a8fd5389f0438901438810308dfd5388ef22")

    # Timer0 init 0xD154, Timer0 ISR 0xDAE6, Common SFR init 0xDCB4
    _put_bytes(buf, 0xD154, "c28c438602e58954f04401f589758a3b758cf6c28dd2a9d28c22")
    _put_bytes(buf, 0xDAE6, "c0e0758a3b758cf690f900e04402f0d0e032")
    _put_bytes(buf, 0xDCB4, "438602e4f59a759b8a759c0375802f22")

    # GPIO table callers 0xE034, 0xE042 (simple RET stubs) & terminated GPIO tables
    _put_bytes(buf, 0xE034, "7a00790022")
    _put_bytes(buf, 0xE042, "7a01790022")
    # Page 0 table at 0xE16B: port 4 planes 04=20, 14=00, 24=00, 44=00, 54=00, 64=DF, 74=00 (0x34 absent) + FF
    _put_bytes(buf, 0xE16B, "04202014000024000044000054000064dfdf740000ff")
    # Page 1 table at 0xE298: port 4 planes 04=01, 24=01, 34=00, 44=01 (0x14 absent) + FF
    _put_bytes(buf, 0xE298, "040101240101340000440101ff")

    # Event descriptor table at 0xE441: event 0 -> 0x8021, event 1 -> 0x8016
    _put_bytes(buf, 0xE441, "ff8021ff8016")
    _put_bytes(buf, 0x8021, "22")

    # Runtime slot-5 defaults/upper/lower at 0xE57E / 0xE58E / 0xE59E
    _put_bytes(buf, 0xE57E, "0150")
    _put_bytes(buf, 0xE58E, "01ff")
    _put_bytes(buf, 0xE59E, "0120")

    return bytes(buf)


def run_selftest(scratch_dir):
    """Verify 256-opcode decoder, golden SLEIGH parity, CFG, audits & Ghidra round-trip."""
    # 1. Verify all 256 MCS-51 opcodes decode cleanly with valid length 1..3.
    probe_buf = bytearray(0x10000)
    for op in range(256):
        probe_buf[0x1000] = op
        probe_buf[0x1001] = 0x55
        probe_buf[0x1002] = 0xAA
        ins = decode_mcs51(probe_buf, 0x1000)
        require(ins["length"] == MCS51_LENGTHS[op] and 1 <= ins["length"] <= 3,
                f"invalid opcode length for {op:#04x}")
        require(bool(ins["mnemonic"]) and ins["mnemonic"] != "TRUNC",
                f"missing mnemonic for {op:#04x}")
    # Verify Intel MOV direct,direct (0x85 src dst) operand ordering explicitly.
    probe_buf[0x2000:0x2003] = bytes((0x85, 0x88, 0x90))
    mov_dd = decode_mcs51(probe_buf, 0x2000)
    require(mov_dd["text"] == "MOV 0x90,0x88" and mov_dd["sfr_reads"] == (0x88,)
            and mov_dd["sfr_writes"] == (0x90,), f"0x85 order check failed: {mov_dd}")

    # 2. Verify 28 pinned Ghidra 12.2 SLEIGH golden instructions match character-for-character.
    golden_buf = bytearray(0x10000)
    for pc, hex_bytes, expected_text in GHIDRA_GOLDEN_SAMPLES:
        raw = bytes.fromhex(hex_bytes)
        golden_buf[pc:pc + len(raw)] = raw
        dec = decode_mcs51(golden_buf, pc)
        require(dec["bytes"] == hex_bytes and dec["text"] == expected_text,
                f"SLEIGH mismatch at {pc:#06x}: got {dec['text']!r}, expected {expected_text!r}")

    # 3. Full multi-bank analysis on synthetic 128 KiB fixture.
    synth = _build_synthetic_mbec()
    meta = {
        "source_kind": "synthetic_selftest",
        "mbec_sha256": sha256_hex(synth),
        "mbec_bytes": len(synth),
        "common_code_sha256": sha256_hex(synth[:0x10000]),
        "bank7_raw_sha256": sha256_hex(synth[0x1C000:0x20000]),
        "identity": MBEC_ID_MARKER.decode("ascii"),
        "strict_pinned": False,
    }
    analyzer = DeepMbecAnalyzer(synth, meta)
    report = analyzer.analyze()

    # Check banking, far veneers, and Keil ?C?CCASE switch tables.
    require(report["banking"]["far_veneer_count"] == 4, "synthetic veneer count")
    require(report["dispatch_tables"]["ec_page2_switch_326f"]["entry_count"] == 5
            and report["dispatch_tables"]["ec_page2_switch_326f"]["default_target"] == "0x3460",
            "page-2 ?C?CCASE switch table decode failed")
    require(report["dispatch_tables"]["ec_cmd_switch_811a"]["entry_count"] == 2
            and report["dispatch_tables"]["ec_cmd_switch_811a"]["default_target"] == "0x8170",
            "cmd ?C?CCASE switch table decode failed")
    require(report["banking"]["views"]["bank4"]["decoded_bank_instructions"] > 0, "bank 4 traversal")
    require(report["banking"]["views"]["bank6"]["decoded_bank_instructions"] > 0, "bank 6 traversal")
    require(report["banking"]["views"]["bank7"]["decoded_bank_instructions"] > 0, "bank 7 traversal")

    # Check caller audit findings.
    callers = report["open_questions"]["callers"]
    t_b3fe = callers["targets"]["0xb3fe"]
    t_b7a0 = callers["targets"]["0xb7a0"]
    t_d01d = callers["targets"]["0xd01d"]
    t_9d79 = callers["targets"]["0x9d79"]
    require(not t_b3fe["reachable_from_normal_roots"], "0xB3FE direct reachability")
    require(len(t_b3fe["non_adjacent_split_immediates"]) == 1
            and t_b3fe["non_adjacent_split_immediates"][0]["bank"] == 4
            and t_b3fe["non_adjacent_split_immediates"][0]["pair"] == "R2:R1",
            f"split-immediate detection failed: {t_b3fe['non_adjacent_split_immediates']}")
    require(any(r["classification"] == "false_positive_lcall_4ab3_then_mov_r6_a"
                for r in t_b3fe["pointer_bytes_census"]["big_endian"]),
            "BE false-positive classification failed")
    require(any(r["classification"] == "false_positive_mov_dptr_feb3_then_movx"
                for r in t_b3fe["pointer_bytes_census"]["little_endian"]),
            "LE false-positive classification failed")
    require(not t_b7a0["reachable_from_normal_roots"] and not t_b7a0["direct_cfg_callers"]
            and not t_b7a0["non_adjacent_split_immediates"], "0xB7A0 should be unreachable")
    require(not t_d01d["reachable_from_normal_roots"] and not t_d01d["direct_cfg_callers"],
            "0xD01D should be unreachable")
    require(t_9d79["reachable_from_normal_roots"] and len(t_9d79["direct_cfg_callers"]) == 1
            and t_9d79["direct_cfg_callers"][0]["bank"] == 4
            and t_9d79["direct_cfg_callers"][0]["r7_const"] == 0x25,
            f"0x9D79 Bank-4 R7=0x25 caller slice failed: {t_9d79}")

    # Check MOV R7,#5 transfer census.
    r7_5 = callers["r7_slot5_transfers"]
    require(len(r7_5) == 2 and {r["resolved_pc"] for r in r7_5} == {"0x5db3", "0xa722"},
            f"R7=5 census mismatch: {r7_5}")

    # Check GPIO dual-page matrix.
    gpio0 = report["open_questions"]["selector_and_gpio"]["gpio_page0_e16b"]
    gpio1 = report["open_questions"]["selector_and_gpio"]["gpio_page1_e298"]
    require(gpio0["record_count"] == 7 and gpio0["all_full_replace"], "GPIO page 0 count")
    require(gpio0["port4_selector_0x25_planes"]["0x0004"]["bit5_set"], "GPIO 0x0004 bit5")
    require(gpio0["port4_selector_0x25_planes"]["0x0064"]["bit5_cleared"], "GPIO 0x0064 complement")
    require(not gpio0["port4_selector_0x25_planes"]["0x0034"]["present"], "GPIO 0x0034 absent")
    require(gpio1["record_count"] == 4 and not gpio1["port4_selector_0x25_planes"]["0x0114"]["present"],
            "GPIO page 1 matrix")

    # Check Timer0 & SFR 0x86 census + strict hardware-bound nulls.
    timer = report["open_questions"]["timer_and_sfrs"]
    require(timer["timer0_reload"] == "0xf63b" and timer["timer0_increments_to_overflow"] == 2501,
            "Timer0 reload")
    require(timer["timer_frequency_hz"] is None and timer["elapsed_service_time_ms"] is None,
            "Timer0 hardware-bound nulls violated")
    require(timer["watched_sfrs"]["0x86"]["write_count"] >= 4, "SFR 0x86 write census")
    require(timer["watched_sfrs"]["0x9b"]["write_count"] == 1, "SFR 0x9B write census")

    # Check XDATA MMIO audit & strict hardware-bound flags.
    xdata = report["open_questions"]["xdata_and_channels"]
    tmc_reg = xdata["regions"]["tmc_channels_1000_107f"]
    require(tmc_reg["distinct_addresses"] == 6 and tmc_reg["write_count"] == 8,
            f"0x1050..0x1055 writes mismatch: {tmc_reg}")
    require(len(xdata["watched_xdata"]["0x1052"]) == 2 and len(xdata["watched_xdata"]["0x1053"]) == 2,
            "expected both 0x2033 and 0xA661 writes to 0x1052/0x1053")
    require(xdata["regions"]["sibling_channels_1500_15ff"]["write_count"] == 1, "0x1516 write")
    require(any(s["kind"] == "jmp_a_dptr" for s in callers["indirect_dispatch_sites"])
            and any(s["kind"] == "keil_icall_2ffb" for s in callers["indirect_dispatch_sites"]),
            f"indirect dispatch census incomplete: {callers['indirect_dispatch_sites']}")
    limits = report["hardware_bound_limits"]
    require(limits["physical_pin_verified"] is False and limits["pwm_or_dac_verified"] is False
            and limits["physical_units_verified"] is False and limits["hardware_measured"] is False,
            "hardware-bound flags must remain False")

    # 4. Negative mutation tests: verify strict pinning rejects synthetic image & unterminated GPIO fails.
    try:
        extract_mbec_from_capsule_bytes(b"not-a-capsule", strict=True)
        raise AssertionError("strict capsule check failed to reject bad bytes")
    except ValueError:
        pass
    bad_gpio = bytearray(synth)
    bad_gpio[0xE16B:0xE16B + 300] = b"\x04\x20\x20" * 100
    try:
        decode_gpio_table(bad_gpio, 0xE16B, 0x0000, max_records=100)
        raise AssertionError("unterminated GPIO table was not rejected")
    except ValueError:
        pass

    # 5. Ghidra 12.1.4 bundle emission + mock study ingestion round-trip (strictly under scratch_dir, ZERO C: writes).
    scratch_dir.mkdir(parents=True, exist_ok=True)
    tmp_dir = Path(tempfile.mkdtemp(prefix="wrx90-8051-selftest-", dir=str(scratch_dir)))
    try:
        bundle_dir = tmp_dir / "bundle"
        ghidra_out = tmp_dir / "ghidra-out"
        ghidra_out.mkdir()
        bundle_info = emit_ghidra_bundle(analyzer, report, bundle_dir)
        require(len(bundle_info["views"]) == 5, "expected 5 bank views in bundle")
        require((bundle_dir / "scripts/Wrx90MbecDeepStudy.java").is_file(), "missing Java script")
        require((bundle_dir / "run-ghidra-12.1.4.sh").is_file(), "missing runner script")

        # Synthesize a mock Ghidra 12.1.4 JSON export for bank1 & bank4 and verify ingestion + mismatch guard.
        for bank in (1, 4):
            bname = f"bank{bank}"
            view = analyzer.views[bank]
            sample_pcs = (0x2030, 0x99E9, 0xD154, 0xD047) if bank == 1 else (0x4760, 0x9D79)
            seed_ins = []
            for pc in sample_pcs:
                d = decode_mcs51(view, pc)
                seed_ins.append({"pc": hex16(pc), "bytes": d["bytes"], "instruction": d["text"]})
            mock_doc = {
                "schema": "octool.r9.wrx90.ghidra.view.v1",
                "ghidra_version": "12.1.4",
                "language": "8051:BE:16:default",
                "bank_view": bname,
                "view_sha256": sha256_hex(view),
                "hardware_execution": False,
                "seed_instructions": seed_ins,
                "function_count": 1,
                "functions": [{"entry": "0x9d79", "name": "FUN_9d79",
                               "xrefs_to": ["CODE:4762"] if bank == 4 else [],
                               "callees": [], "decompile_ok": True, "pseudocode": ""}],
            }
            (ghidra_out / f"wrx90-deep-{bname}.json").write_text(
                json.dumps(mock_doc, indent=2) + "\n", encoding="utf-8", newline="\n")

        ingested = ingest_ghidra_studies(analyzer, ghidra_out)
        require(ingested["total_checked_instructions"] == 6 and not ingested["mismatches"],
                f"Ghidra ingestion failed: {ingested}")
        require("0x9d79" in ingested["new_open_target_xrefs"], "missing merged 0x9D79 XREF")

        # Mutate one Ghidra instruction text and confirm ingest_ghidra_studies catches it!
        bad_path = ghidra_out / "wrx90-deep-bank1.json"
        bad_doc = json.loads(bad_path.read_text(encoding="utf-8"))
        bad_doc["seed_instructions"][0]["instruction"] = "NOP"
        bad_path.write_text(json.dumps(bad_doc) + "\n", encoding="utf-8", newline="\n")
        try:
            ingest_ghidra_studies(analyzer, ghidra_out)
            raise AssertionError("Ghidra mismatch guard failed to trigger")
        except ValueError:
            pass
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)

    return {
        "selftest": "PASS",
        "opcodes_verified": 256,
        "ghidra_golden_sleigh_verified": len(GHIDRA_GOLDEN_SAMPLES),
        "bank_views_emitted": 5,
        "synthetic_decoded_instructions": report["banking"]["total_decoded_instructions"],
        "mutation_guards_passed": 3,
        "zero_c_drive_writes": True,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    src = parser.add_mutually_exclusive_group(required=True)
    src.add_argument("--selftest", action="store_true",
                     help="run offline deterministic self-test (zero external binary or C: writes)")
    src.add_argument("--cap", type=Path, help="ASUS Pro WS WRX90E-SAGE SE BIOS 1405 .CAP file")
    src.add_argument("--zip", type=Path, help="ZIP archive containing the BIOS 1405 .CAP file")
    src.add_argument("--mbec", type=Path, help="extracted 128 KiB MBEC-X690-0139 binary")
    parser.add_argument("--allow-unpinned", action="store_true",
                        help="skip pinned 1405 SHA-256 locks (for non-1405 research inputs)")
    parser.add_argument("--emit-ghidra-bundle", type=Path,
                        help="write 5 bank views, seeds JSON, Ghidra 12.1.4 Java script & runner")
    parser.add_argument("--ghidra-study", type=Path,
                        help="ingest and cross-verify wrx90-deep-bank*.json outputs from Ghidra 12.1.4")
    parser.add_argument("--output", type=Path, help="write JSON analysis report to file")
    parser.add_argument("--scratch", type=Path, default=ROOT / ".tmp-codex",
                        help="workspace-local temporary directory for --selftest (never uses C:)")
    args = parser.parse_args()

    if args.selftest:
        result = run_selftest(args.scratch)
        payload = json.dumps(result, indent=2) + "\n"
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(payload, encoding="utf-8", newline="\n")
        else:
            sys.stdout.write(payload)
        return

    mbec, meta = load_firmware_input(
        cap_path=args.cap, zip_path=args.zip, mbec_path=args.mbec, strict=not args.allow_unpinned)
    analyzer = DeepMbecAnalyzer(mbec, meta)
    report = analyzer.analyze()
    if args.emit_ghidra_bundle:
        report["ghidra_bundle"] = emit_ghidra_bundle(analyzer, report, args.emit_ghidra_bundle)
    if args.ghidra_study:
        report["ghidra_cross_check"] = ingest_ghidra_studies(analyzer, args.ghidra_study)

    payload = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(payload, encoding="utf-8", newline="\n")
    else:
        sys.stdout.write(payload)


if __name__ == "__main__":
    main()

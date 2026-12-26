#!/usr/bin/env python3
"""Deep Banks 4/5/6 analyzer for ASUS Pro WS WRX90E-SAGE SE BIOS 1405 8051 EC
($ecinfo$MBEC-X690-0139).

Implements:
  1. Synchronized multi-bank MCS-51 CFG traversal across Common + Banks 1, 4, 5, 6, 7
     with exact Keil C51 inline-data & switch-table fidelity:
       - ?C?LSTKXDATA (0x2F4D): skips 4 inline constant bytes & records 4-byte XDATA write
       - ?C?CCASE     (0x2FA8): 8-bit inline switch table (no table-as-code fallthrough)
       - ?C?ICASE     (0x2FCE): 16-bit inline switch table (no table-as-code fallthrough)
  2. Cross-bank far-veneer callgraph resolution across all 213 veneers (46 in Bank 4,
     19 in Bank 5, 38 in Bank 6, plus Banks 1 & 7), including automatic discovery of
     Keil 0xFF <hi> <lo> CODE vtables (e.g. Bank-5 VRM vtable, Bank-6 CLKGEN/RMI vtable,
     Bank-4 PinCtrlOver table) and BE16 veneer dispatch tables.
  3. XDATA & EC RAM Bank 0..4 register access extraction matched against OCTool's
     EC_NEW / wr_ecram / rd_ecram register catalog (Bank 0=0xF400..0xF4FF,
     Bank 1=0xF500..0xF5FF, Bank 2=0xF600..0xF6FF, Bank 3=0xF700..0xF7FF,
     Bank 4=0xF000..0xF0FF virtualized via 0x3DDD/0x3BB8).
  4. Multi-signal Fan / VRM / Thermal / GPIO / SMBus / CLKGEN SFR & MMIO handler tagging
     (explicitly separating direct SFR ops from transitive Common-helper SFR reach).
  5. Ghidra 12.1.4 MCS-51 (8051:BE:16:default) Banks 4/5/6 bundle emission &
     symbol-aware SLEIGH/decompiler JSON cross-verification.
  6. Self-contained offline --selftest over a synthetic 5-bank 128 KiB EC firmware with
     far veneers, Keil inline helpers, EC RAM Bank 0..4 writes, and fan/VRM/thermal SFRs.

Strict integrity boundary:
  hardware_accessed = false, hardware_measured = false.
  Static bytecode analysis NEVER fabricates MCU package pins, schematic nets, PWM vs DAC
  electrical identity, physical transfer units (mV/MHz/degC/% duty), or oscillator Hz.
"""

import argparse
from collections import Counter, defaultdict, deque
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import shutil
import sys
import tempfile
import zipfile


ROOT = Path(__file__).resolve().parents[2]
SCHEMA_VERSION = "octool.r10.wrx90.8051.banks456.v1"

# Verified public ASUS Pro WS WRX90E-SAGE SE BIOS 1405 release identity
# (independently confirmed against official ASUS CDN + SkyWalkerAMD/BIOS-Parametrorum-Praedefinitorum).
ASUS_BIOS_VERSION = "1405"
ASUS_PUBLIC_ZIP_URL = (
    "https://dlcdnets.asus.com/pub/ASUS/mb/BIOS/Pro-WS-WRX90E-SAGE-SE-ASUS-1405.zip"
)
ASUS_SUPPORT_URL = (
    "https://www.asus.com/uk/motherboards-components/motherboards/workstation/"
    "pro-ws-wrx90e-sage-se/helpdesk_bios?model2Name=Pro-WS-WRX90E-SAGE-SE"
)
ZIP_NAME = "Pro-WS-WRX90E-SAGE-SE-ASUS-1405.zip"
ZIP_SIZE = 13700760
ZIP_SHA256 = "0514289740a8f0acbced89bb574c86b1a392b1b118784ca97b3c7b511cfa77da"

# Pinned 64 KiB view SHA-256 digests across all 5 active banks of MBEC-X690-0139.
PINNED_BANK_VIEW_SHA256 = {
    1: "d060c7323472e33b0d40c73a565ad00cad046acefa2ad310ff3b55c9714af44f",
    4: "997722381a2afa2875b40a9f2cae7d02a2e3b75706c962e2df14f27559313aea",
    5: "584d66f856aa35169517b3ee07d8f25deb9c6853f690d2a1b48c1b32158b164a",
    6: "ef7076c8513ef5122c5f93460ef8c0366fe68b78a44f7dd7ba0c454ae19b309f",
    7: "f41e036be2d07be9616960278db605cd97b1e499db8f1bfcdb26c9bb4a6572ee",
}

TARGET_BANKS_DEFAULT = (4, 5, 6)

# Keil C51 runtime helper entry addresses in MBEC-X690-0139 common CODE.
KEIL_LSTXDATA_ADDR = 0x2F41    # Stores R4:R5:R6:R7 to @DPTR..@DPTR+3, normal RET
KEIL_LSTKXDATA_ADDR = 0x2F4D   # Pops PC -> copies 4 inline CODE bytes to @DPTR..@DPTR+3 -> resumes PC+4
KEIL_CCASE_ADDR = 0x2FA8       # 8-bit inline switch: (hi, lo, val)* + 00 00 def_hi def_lo
KEIL_ICASE_ADDR = 0x2FCE       # 16-bit inline switch: (hi, lo, v_hi, v_lo)* + 00 00 def_hi def_lo
KEIL_ICALL_ADDR = 0x2FFB       # Indirect call via R2:R1 -> DPH:DPL; JMP @A+DPTR

# Known MBEC-X690-0139 common helper roles (verified statically from 1405 bytecode).
COMMON_HELPER_TAGS = {
    0xD867: ("logger", "serial_diagnostic_logger"),
    0xD344: ("gpio_pinctrl", "gpio_pin_helper_d344"),
    0xD420: ("gpio_pinctrl", "gpio_pin_helper_d420"),
    0xD37B: ("gpio_pinctrl", "gpio_pin_helper_d37b"),
    0x0D4F: ("gpio_pinctrl", "gpio_page0_bit_set_0d4f"),
    0x9D79: ("gpio_pinctrl", "gpio_page1_bit_clear_9d79"),
    0xC6AA: ("smbus_i2c_bus", "smbus_master_tx_c6aa"),
    0xC0C6: ("smbus_i2c_bus", "smbus_master_rx_c0c6"),
    0xB260: ("smbus_i2c_bus", "smbus_master_xfer_b260"),
    0xD9CC: ("vrm", "vrm_descriptor_table_lookup_d9cc"),
    0xA661: ("fan_pwm_dac", "tmc_channel_runtime_init_a661"),
    0xA722: ("fan_pwm_dac", "tmc_slot_queue_setter_a722"),
    0x2033: ("fan_pwm_dac", "tmc_slot_slew_service_2033"),
    0xD154: ("fan_pwm_dac", "timer0_init_d154"),
    0xD01D: ("fan_pwm_dac", "timer0_poll_borrow_d01d"),
}

# EC RAM Bank 0..4 dispatch entry points in MBEC-X690-0139.
EC_BANK_DISPATCHERS = {
    (0, "read"): 0xBA10,
    (0, "write"): 0x89FA,
    (1, "read"): 0xBEA5,
    (1, "write"): 0x8695,
    (2, "read"): 0xBBF2,
    (2, "write"): 0x31C9,
    (3, "read"): 0xD8E0,
    (3, "write"): 0x8857,
    (4, "read"): 0x3DDD,
    (4, "write"): 0x3BB8,
}

# OCTool EC_NEW / wr_ecram / rd_ecram Bank 0..4 register catalog (cross-referenced from gui/core/).
# Tuple format: (ec_bank, reg_start, reg_end_inclusive, name, domain, octool_source)
OCTOOL_EC_NEW_MAP = (
    # Bank 0 -> XDATA 0xF400..0xF4FF
    (0, 0x00, 0x00, "ec_smbus_cmd", "smbus_i2c_bus", "r8_amd_gaps/r8_unported_panels: EC-SMBus opcode 0x06..0x0B,0x30/0x31"),
    (0, 0x01, 0x01, "ec_smbus_status", "smbus_i2c_bus", "r8_amd_gaps/r84_s02b_board_eng: EC-SMBus completion/busy status"),
    (0, 0x02, 0x02, "ec_smbus_addr", "smbus_i2c_bus", "r8_amd_gaps/r8_unported_panels: 7-bit I2C/SMBus device address"),
    (0, 0x03, 0x03, "ec_smbus_reg", "smbus_i2c_bus", "r8_amd_gaps/r8_unported_panels: SMBus command/register offset"),
    (0, 0x04, 0x23, "ec_smbus_data_buf", "smbus_i2c_bus", "r8_amd_gaps/r8_unported_panels: SMBus byte/word/block payload"),
    (0, 0x24, 0x24, "ec_smbus_block_len", "smbus_i2c_bus", "r8_amd_gaps/r8_unported_panels: SMBus block transfer length"),
    (0, 0x28, 0x28, "ec_i2c_bus_mux_ctrl", "smbus_i2c_bus", "r84_s02a/r84_s02b/r8_amd_gaps: EC I2C bus mux / stopec"),
    (0, 0x3B, 0x3B, "ec_board_feature_3b", "board_ctrl", "r84_s02b_board_eng: EC[0,0x3b] board feature probe"),
    (0, 0x40, 0x40, "ec_vrm_mux_release", "vrm", "r8_bus_vrm/r84_s06_ddr5_mem/r8_new_panels: bit 6 stopec/mux release"),
    (0, 0xD0, 0xD5, "ec_fw_event_gate_flags", "board_ctrl", "MBEC-X690: F4D0.4 TMC pending, F4D1.6 RF gate, F4D2.7 sched idx24"),
    (0, 0xD6, 0xD6, "ec_vclamp2_enable", "vrm", "r84_s02a_board_vrm: v_clamp2 enable bit 5"),
    (0, 0xDF, 0xDF, "ec_vrm_model_id", "vrm", "MBEC-X690: 0xD9CC indexes 15-byte VRM table at CODE 0xE4ED"),
    (0, 0xE7, 0xE7, "ec_oc_mode_e7", "vrm", "r8_intel_gaps: EC[0,0xe7] OC/mode readback"),
    (0, 0xE8, 0xE9, "ec_asusvrm_ctrl_e8_e9", "vrm", "r84_s02a_board_vrm: EC[0,0xe8] strobe 1/2, EC[0,0xe9] value"),
    (0, 0xF1, 0xF1, "ec_loadline_level_f1", "vrm", "r84_s02b_board_eng/r84_s08_s09_db_bt: rd_ec_ll_cometi loadline"),
    (0, 0xFF, 0xFF, "ec_bank_select", "board_ctrl", "EC::Rd_ECRAM/Wr_ECRAM: bank selector 0..4 (XDATA[0xF4FF])"),
    # Bank 1 -> XDATA 0xF500..0xF5FF
    (1, 0x28, 0x2D, "ec_board_eng_status_28_2d", "board_ctrl", "r84_s02b_board_eng: EC[1,0x28..0x2d] telemetry reads"),
    (1, 0x37, 0x38, "ec_board_eng_ctrl_37_38", "board_ctrl", "r84_s02b_board_eng: EC[1,0x37..0x38] writes"),
    (1, 0x64, 0x68, "ec_vlatch_ctrl_minmax", "vrm", "r84_s02a_board_vrm: VLatch run 0x64, BE16 min/max 0x65..0x68"),
    (1, 0x70, 0x7A, "ec_ddr5_pmic_ctrl_70_7a", "vrm", "r84_s06_ddr5_mem: DDR5 EC Bank 1 control registers"),
    (1, 0x7F, 0x89, "ec_vclamp_thermal_7f_89", "thermal", "r84_s02a_board_vrm: v_clamp2/3 temp/hyst/current/dyn enable"),
    (1, 0x90, 0x97, "ec_bank1_ext_sel_90_97", "board_ctrl", "MBEC-X690: XDATA[0xF592] selector passed to Bank 6 0x554B"),
    (1, 0x98, 0x9B, "ec_ringdos_ctrl_98_9b", "vrm", "r84_s02a_board_vrm: RingDOS currentA/lowRatio/highRatio/sleep"),
    (1, 0xA0, 0xA0, "ec_mode_a0", "board_ctrl", "r8_new_panels/r8_unported_panels: EC[1,0xa0] operating mode"),
    (1, 0xC1, 0xC7, "ec_rmi_algo_level_c1_c7", "thermal", "r84_s02a/r84_s06 + Bank 6 0x43A7: RMI enable/cond/algo/action/level"),
    # Bank 2 -> XDATA 0xF600..0xF6FF
    (2, 0x0B, 0x2F, "ec_bank2_sensor_block", "thermal", "r8_unported_panels: EC[2,0x0b..0x2f] sensor/board block"),
    (2, 0x4A, 0x4A, "ec_vclamp_preclear_4a", "thermal", "r84_s02a_board_vrm: v_clamp pre-clear register"),
    (2, 0x50, 0x56, "ec_indexed_tmc_rf_50_56", "fan_pwm_dac", "MBEC-X690: idx sel 0x50, BE16 stage 0x53..0x54 -> Bank 6/7"),
    (2, 0x58, 0x5D, "ec_tr5_mb2_tuner_58_5d", "vrm", "r8_amd_gaps/r84_s02a/board_tr5: tr5_mb2 & nvl_tuners enable"),
    (2, 0x8F, 0x9D, "ec_plc_pinctrl_8f_9d", "gpio_pinctrl", "MBEC-X690 Bank 4: PLC / PinCtrl / OLED state registers"),
    (2, 0xC0, 0xC4, "ec_amd_oc_board_c0_c4", "clkgen_rf_aux", "r84_s02b_board_eng/r84_s03_amd_oc + Bank 6: AMD OC / board eng"),
    # Bank 3 -> XDATA 0xF700..0xF7FF
    (3, 0x36, 0x3B, "ec_dyn_vclamp_curves", "thermal", "r84_s07_ui_util: 3 BE16 dynamic v_clamp curves"),
    (3, 0x64, 0x73, "ec_tmc_slot_requests", "fan_pwm_dac", "r8_amd_gaps/tr5_mb2: 8-slot TMC BE16 requests (slot 5 = 0x6E..0x6F)"),
    (3, 0x84, 0x93, "ec_tmc_slot_upper_bounds", "fan_pwm_dac", "MBEC-X690: 8-slot TMC upper bounds (slot 5 = 0x8E..0x8F)"),
    (3, 0xA4, 0xB3, "ec_tmc_slot_lower_bounds", "fan_pwm_dac", "MBEC-X690: 8-slot TMC lower bounds (slot 5 = 0xAE..0xAF)"),
    # Bank 4 -> Virtualized VRM telemetry/arb bank (XDATA 0xF000..0xF0FF via 0x3DDD/0x3BB8)
    (4, 0x00, 0x00, "ec_vrm_arb_mode", "vrm", "r8_bus_vrm/r84_s01/r84_s02a: stopec=0, startec/run=2 (XDATA[0xF01F])"),
    (4, 0x02, 0x02, "ec_vrm_rail_select", "vrm", "r84_s02a/r84_s08_s09: active VRM rail index (XDATA[0xF048])"),
    (4, 0x03, 0x05, "ec_vrm_rail_meta_count", "vrm", "r84_s02a/r84_s08_s09/r8_amd_gaps: rail probe & rail count"),
    (4, 0x07, 0x0A, "ec_vrm_bus_ctrl_07_0a", "vrm", "r8_amd_gaps: EC Bank 4 VRM bus control"),
    (4, 0x17, 0x18, "ec_vrm_telem_temp_be16", "thermal", "r84_s02a_board_vrm VRM_ECRAM: 16-bit BE temp (XDATA 0xF020+8*rail)"),
    (4, 0x19, 0x1A, "ec_vrm_telem_vout_be16", "vrm", "r84_s02a_board_vrm VRM_ECRAM: 16-bit BE Vout (XDATA 0xF022+8*rail)"),
    (4, 0x1B, 0x1C, "ec_vrm_telem_iout_be16", "vrm", "r84_s02a_board_vrm VRM_ECRAM: 16-bit BE Iout (XDATA 0xF024+8*rail)"),
    (4, 0x1D, 0x1E, "ec_vrm_telem_pout_be16", "vrm", "r84_s02a_board_vrm VRM_ECRAM: 16-bit BE Pout (XDATA 0xF026+8*rail)"),
)

# SFR domain hints (strictly structural MCS-51 / observed-bytecode roles; never fabricates datasheet pins).
SFR_DOMAIN_HINTS = {
    0x80: ("gpio_pinctrl", "P0"),
    0x85: ("board_ctrl", "SFR_85"),
    0x86: ("fan_pwm_dac", "SFR_86_timer_clock_ctrl"),
    0x88: ("fan_pwm_dac", "TCON"),
    0x89: ("fan_pwm_dac", "TMOD"),
    0x8A: ("fan_pwm_dac", "TL0"),
    0x8B: ("fan_pwm_dac", "TL1"),
    0x8C: ("fan_pwm_dac", "TH0"),
    0x8D: ("fan_pwm_dac", "TH1"),
    0x90: ("smbus_i2c_bus", "P1"),
    0x98: ("logger", "SCON"),
    0x99: ("logger", "SBUF"),
    0x9A: ("board_ctrl", "SFR_9a"),
    0x9B: ("board_ctrl", "SFR_9b"),
    0x9C: ("board_ctrl", "SFR_9c"),
    0xA0: ("gpio_pinctrl", "P2"),
    0xA8: ("board_ctrl", "IE"),
    0xB0: ("gpio_pinctrl", "P3"),
    0xB8: ("board_ctrl", "IP"),
    0xC8: ("fan_pwm_dac", "T2CON_or_SFR_c8"),
    0xCA: ("fan_pwm_dac", "RCAP2L_or_SFR_ca"),
    0xCB: ("fan_pwm_dac", "RCAP2H_or_SFR_cb"),
    0xCC: ("fan_pwm_dac", "TL2_or_SFR_cc"),
    0xCD: ("fan_pwm_dac", "TH2_or_SFR_cd"),
}

# Subsystem string markers for deterministic handler tagging.
STRING_DOMAIN_RULES = (
    ("vrm", ("vrm", "ov danger", "ov_err", "vbootreset", "oc mode", "pmic", "check version")),
    ("thermal", ("thermal", "rmi level", "ov danger")),
    ("fan_pwm_dac", ("refctrl", "sio_detect", "fan", "pwm", "tach")),
    ("gpio_pinctrl", ("pinctrl", "pltrst", "power_on", "power_off")),
    ("smbus_i2c_bus", ("smbh", "smberr", "write fail", "read fail", "eeprom", "plc")),
    ("clkgen_rf_aux", ("clkgen", "rf_turnoff", "oled")),
)

CORE_DATA_SFRS = frozenset((0x81, 0x82, 0x83, 0xD0, 0xE0, 0xF0))


def _load_deep_module():
    deep_path = Path(__file__).with_name("firmware-wrx90-8051-deep.py")
    spec = importlib.util.spec_from_file_location("firmware_wrx90_8051_deep", deep_path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"unable to load sibling module {deep_path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


DEEP = _load_deep_module()


def sha256_hex(data):
    return hashlib.sha256(data).hexdigest()


def require(cond, msg):
    if not cond:
        raise ValueError(msg)


def hex16(v):
    return f"0x{v & 0xFFFF:04x}"


def hex8(v):
    return f"0x{v & 0xFF:02x}"


def xdata_to_ec_bank_reg(addr):
    """Map an 8051 XDATA address to (ec_bank, ec_reg, backing_kind) if in EC RAM Banks 0..4."""
    if 0xF400 <= addr <= 0xF4FF:
        return 0, addr & 0xFF, "direct_xram_bank0"
    if 0xF500 <= addr <= 0xF5FF:
        return 1, addr & 0xFF, "direct_xram_bank1"
    if 0xF600 <= addr <= 0xF6FF:
        return 2, addr & 0xFF, "direct_xram_bank2"
    if 0xF700 <= addr <= 0xF7FF:
        return 3, addr & 0xFF, "direct_xram_bank3"
    if addr == 0xF01F:
        return 4, 0x00, "virtual_bank4_arb_f01f"
    if addr == 0xF048:
        return 4, 0x02, "virtual_bank4_rail_sel_f048"
    if 0xF020 <= addr <= 0xF047:
        off = (addr - 0xF020) % 8
        return 4, 0x17 + off, f"virtual_bank4_telem_rail_{(addr - 0xF020) // 8}"
    if 0xF000 <= addr <= 0xF0FF:
        return 4, addr & 0xFF, "virtual_bank4_xram_f000"
    return None


def lookup_octool_ec_register(ec_bank, ec_reg):
    """Cross-match (ec_bank, ec_reg) against OCTool's EC_NEW / wr_ecram / rd_ecram catalog."""
    for b, lo, hi, name, domain, src in OCTOOL_EC_NEW_MAP:
        if b == ec_bank and lo <= ec_reg <= hi:
            return {
                "matched_octool_ec_new": True,
                "octool_name": name,
                "domain": domain,
                "octool_source": src,
            }
    return {
        "matched_octool_ec_new": False,
        "octool_name": None,
        "domain": None,
        "octool_source": None,
    }


def parse_keil_icase_table(view, anchor_pc, max_entries=128):
    """Decode Keil C51 ?C?ICASE 4-byte (target_hi, target_lo, val_hi, val_lo) entries."""
    entries = []
    default_target = None
    pos = anchor_pc & 0xFFFF
    for _ in range(max_entries):
        if pos + 4 > len(view):
            break
        hi, lo = view[pos], view[pos + 1]
        if hi == 0 and lo == 0:
            default_target = (view[pos + 2] << 8) | view[pos + 3]
            pos += 4
            break
        if hi == 0xFF and lo == 0xFF:
            break
        val = (view[pos + 2] << 8) | view[pos + 3]
        target = (hi << 8) | lo
        entries.append({
            "table_offset": hex16(pos),
            "case_value": hex16(val),
            "target": hex16(target),
            "target_int": target,
        })
        pos += 4
    return {
        "anchor_offset": hex16(anchor_pc),
        "end_offset": hex16(pos),
        "entry_count": len(entries),
        "default_target": hex16(default_target) if default_target is not None else None,
        "default_target_int": default_target,
        "entries": entries,
    }


def _has_keil_pop_dptr_sig(view, addr, max_scan=10):
    """Check whether common helper at addr contains POP DPH; POP DPL (D0 83 D0 82)."""
    if addr + max_scan > len(view):
        return False
    return b"\xd0\x83\xd0\x82" in view[addr:addr + max_scan]


def load_verified_input(cap_path=None, zip_path=None, mbec_path=None, strict=True):
    """Load and cryptographically verify ZIP, CAP, or raw 128 KiB MBEC firmware."""
    if zip_path is not None and strict:
        raw_zip = zip_path.read_bytes()
        z_sha = sha256_hex(raw_zip)
        require(
            len(raw_zip) == ZIP_SIZE and z_sha == ZIP_SHA256,
            f"ZIP digest mismatch: got {z_sha} ({len(raw_zip)} B), expected {ZIP_SHA256} ({ZIP_SIZE} B)",
        )
    mbec, meta = DEEP.load_firmware_input(
        cap_path=cap_path, zip_path=zip_path, mbec_path=mbec_path, strict=strict
    )
    if strict:
        for bank, expected_sha in PINNED_BANK_VIEW_SHA256.items():
            actual = sha256_hex(DEEP.build_bank_view(mbec, bank))
            require(
                actual == expected_sha,
                f"bank{bank} view SHA-256 mismatch: got {actual}, expected {expected_sha}",
            )
    if zip_path is not None:
        meta["asus_public_url"] = ASUS_PUBLIC_ZIP_URL
        meta["asus_support_url"] = ASUS_SUPPORT_URL
        meta["bios_version"] = ASUS_BIOS_VERSION
    return mbec, meta


# ---------------------------------------------------------------------------
# Synchronized Multi-Bank Analyzer Focused on Banks 4, 5, 6
# ---------------------------------------------------------------------------

class Banks456Analyzer:
    """Cross-bank callgraph, EC RAM Bank 0..4, and Fan/VRM/Thermal SFR analyzer."""

    def __init__(self, mbec, source_meta, focus_banks=TARGET_BANKS_DEFAULT):
        self.mbec = mbec
        self.source_meta = source_meta
        self.focus_banks = tuple(sorted(set(focus_banks)))
        self.views = {b: DEEP.build_bank_view(mbec, b) for b in DEEP.ACTIVE_BANKS}
        self.common_view = self.views[1]
        self.veneers = DEEP.parse_far_veneers(mbec)
        self.veneer_by_target = {
            (v["bank"], v["target_int"]): site for site, v in self.veneers.items()
        }

        # Verify Keil C51 inline-data / switch-table helpers on this image.
        self.keil_lstkxdata = (
            KEIL_LSTKXDATA_ADDR
            if _has_keil_pop_dptr_sig(self.common_view, KEIL_LSTKXDATA_ADDR)
            else None
        )
        self.keil_ccase = (
            KEIL_CCASE_ADDR
            if _has_keil_pop_dptr_sig(self.common_view, KEIL_CCASE_ADDR, max_scan=4)
            else None
        )
        self.keil_icase = (
            KEIL_ICASE_ADDR
            if _has_keil_pop_dptr_sig(self.common_view, KEIL_ICASE_ADDR, max_scan=4)
            else None
        )

        # Discovered structures
        self.instructions = {}             # (bank, pc) -> decoded dict
        self.edges = defaultdict(list)     # (bank, pc) -> [(dst_bank, dst_pc, kind)]
        self.callers = defaultdict(list)   # (dst_bank, dst_pc) -> [(src_bank, src_pc, kind)]
        self.ccase_tables = {}             # (bank, call_pc) -> table dict
        self.icase_tables = {}             # (bank, call_pc) -> table dict
        self.jmptbl_tables = {}            # (bank, jmp_pc) -> JMP @A+DPTR table dict
        self.lstkxdata_sites = {}          # (bank, call_pc) -> 4-byte inline payload bytes
        self.pointer_table_refs = defaultdict(list)  # veneer_site -> list of table ref dicts
        self.function_entries = defaultdict(set)     # (bank, pc) -> set of provenance tags
        self.insn_owner = {}               # (bank, pc) -> (fn_bank, fn_entry_pc)
        self.func_insns = defaultdict(set) # (fn_bank, fn_entry_pc) -> set of (bank, pc)
        self.func_callees = defaultdict(set)  # fn_node -> set of (callee_fn_node, kind, veneer_site)
        self.func_callers = defaultdict(set)  # callee_fn_node -> set of (caller_fn_node, kind, veneer_site)
        self.func_xdata = defaultdict(list)   # fn_node -> list of xdata access dicts
        self.func_sfrs = defaultdict(list)    # fn_node -> list of direct SFR access dicts
        self.func_strings = defaultdict(list) # fn_node -> list of referenced CODE ASCII strings
        self.func_computed_pages = defaultdict(set)  # fn_node -> set of computed high pages
        self.ec_dispatcher_bank_routes = []   # EC Bank 0..4 case -> Bank 4/5/6 veneer routes

    def _view_for(self, bank):
        return self.common_view if bank == 0 else self.views[bank]

    def _is_padding_run(self, view, pc):
        if pc + 16 > len(view):
            return False
        w = view[pc:pc + 16]
        return w == b"\x00" * 16 or w == b"\xff" * 16

    def _scan_veneer_pointer_tables(self):
        """Find Keil 0xFF <hi> <lo> generic CODE pointer tables & BE16 veneer tables."""
        veneer_sites = set(self.veneers)
        # Scan common CODE regions (0x0000..0x3FFF and 0x8000..0xFFFF) plus bank regions
        for region_start, region_end in ((0x0000, 0x4000), (0x8000, 0x10000)):
            pos = region_start
            while pos + 3 <= region_end:
                if self.mbec[pos] == 0xFF:
                    cand = (self.mbec[pos + 1] << 8) | self.mbec[pos + 2]
                    if cand in veneer_sites:
                        self.pointer_table_refs[cand].append({
                            "kind": "keil_code_ptr_ff",
                            "table_offset": hex16(pos),
                            "bank": 0,
                        })
                        pos += 3
                        continue
                pos += 1

        # Also detect contiguous >= 3-entry BE16 veneer pointer arrays (e.g. 0xE675 in MBEC-X690).
        for region_start, region_end in ((0x0000, 0x4000), (0x8000, 0x10000)):
            pos = region_start
            while pos + 6 <= region_end:
                run = []
                cur = pos
                while cur + 2 <= region_end:
                    cand = (self.mbec[cur] << 8) | self.mbec[cur + 1]
                    if cand in veneer_sites and (cur == 0 or self.mbec[cur - 1] not in (0x02, 0x12, 0x90)):
                        run.append((cur, cand))
                        cur += 2
                    else:
                        break
                if len(run) >= 3:
                    for off, cand in run:
                        # Avoid double-counting bytes already matched as 0xFF <hi> <lo>.
                        if not any(r["table_offset"] == hex16(off - 1) for r in self.pointer_table_refs[cand]):
                            self.pointer_table_refs[cand].append({
                                "kind": "be16_veneer_table",
                                "table_offset": hex16(off),
                                "table_start": hex16(pos),
                                "table_entries": len(run),
                                "bank": 0,
                            })
                    pos = cur
                else:
                    pos += 1

    def _collect_initial_seeds(self):
        seeds = []

        def add(bank, pc, tag, is_func=True):
            if pc is None:
                return
            node = DEEP.canonical_node(bank, pc)
            if self._is_padding_run(self._view_for(node[0]), node[1]):
                return
            seeds.append(node)
            if is_func:
                self.function_entries[node].add(tag)

        for vec in DEEP.parse_interrupt_vectors(self.common_view, 0x0000):
            if vec["active"] and vec["target"] is not None:
                add(1, int(vec["target"], 16), f"low_vector:{vec['slot']}")
        for vec in DEEP.parse_interrupt_vectors(self.common_view, 0x8000):
            if vec["active"] and vec["target"] is not None:
                add(1, int(vec["target"], 16), f"app_vector:{vec['slot']}")
        for ev in DEEP.parse_event_descriptors(self.mbec):
            add(1, ev["target_int"], f"event:{ev['event']}")
        for st in DEEP.parse_state_table(self.mbec):
            add(1, st["target_int"], f"state:{st['state']}")
        for (ec_bank, op), pc in EC_BANK_DISPATCHERS.items():
            add(1, pc, f"ec_bank{ec_bank}_{op}_dispatch")
        for pc, tag in (
            (0x0200, "boot_fallback"),
            (0x0340, "boot_channel_init"),
            (0x2030, "checked_entry"),
            (0x2033, "common_slot_service"),
            (0x80FE, "ec_host_cmd_dispatch"),
            (0x84BE, "fe38_state_dispatch"),
            (0x99E9, "runtime_startup"),
            (0xA661, "runtime_channel_init"),
            (0xA722, "common_slot_setter"),
            (0xB0B8, "event_scanner"),
            (0xB2EA, "timer_phase_dispatch"),
            (0xBFEF, "ec_read_dispatch"),
            (0xC326, "runtime_main"),
            (0xC5A7, "ec_write_dispatch"),
            (0xD154, "timer0_init"),
            (0xDCB4, "common_sfr_init"),
            (0xDF39, "service_wrapper"),
            (0xE034, "gpio_page0_init"),
            (0xE042, "gpio_page1_init"),
            (0xB3FE, "explicit_open_b3fe"),
            (0xB7A0, "explicit_open_b7a0"),
            (0xD01D, "explicit_open_d01d"),
            (0x9D79, "explicit_open_9d79"),
        ):
            add(1, pc, tag)
        for pc in DEEP.R6_STARTUP_STUBS:
            add(1, pc, "r6_startup_stub")
        for pc in DEEP.R5_SCHEDULER_STUBS:
            add(1, pc, "r5_scheduler_stub")

        # Seed ALL far veneers (including every veneer in Banks 4, 5, 6 and Banks 1, 7).
        for site, v in sorted(self.veneers.items()):
            add(v["bank"], v["target_int"], f"far_veneer:{hex16(site)}")

        # Also pre-scan all LCALL 0x2FA8 (?C?CCASE) and LCALL 0x2FCE (?C?ICASE) in Common
        # and target banks so switch-case targets are reachable even if reached indirectly.
        if self.keil_ccase is not None:
            pat = bytes((0x12, self.keil_ccase >> 8, self.keil_ccase & 0xFF))
            off = 0
            while True:
                hit = self.mbec.find(pat, off)
                if hit == -1:
                    break
                off = hit + 1
                b, pc = DEEP.file_offset_to_bank_pc(hit)
                if b in (0, 1, 4, 5, 6, 7):
                    view = self._view_for(b)
                    tbl = DEEP.parse_keil_ccase_table(view, (pc + 3) & 0xFFFF, max_entries=256)
                    if tbl["entry_count"] > 0 and tbl["default_target_int"] is not None:
                        for row in tbl["entries"]:
                            add(b if b else 1, row["target_int"], f"ccase:{hex16(pc)}", is_func=False)
                        add(b if b else 1, tbl["default_target_int"], f"ccase_def:{hex16(pc)}", is_func=False)
        return seeds

    def _record_edge(self, src, dst, kind, seen, queue):
        self.edges[src].append((dst[0], dst[1], kind))
        if kind in ("call", "far_call", "jump", "far_jump", "branch", "ccase_case", "ccase_default", "icase_case", "icase_default", "jmptbl_case"):
            self.callers[dst].append((src[0], src[1], kind))
        if kind in ("call", "far_call"):
            self.function_entries[dst].add(f"{kind}_target")
        if dst not in seen:
            seen.add(dst)
            queue.append(dst)

    def _resolve_jmp_a_dptr_table(self, view, bank, jmp_pc):
        """Resolve Keil C51 JMP @A+DPTR (0x73) inline 3-byte LJMP or 2-byte SJMP/AJMP jump tables."""
        # Standard Keil C51 3-byte LJMP dispatch idiom:
        #   [CJNE A,#N,+0; JC +3; LJMP def]  MOV DPTR,#tbl (90 hi lo); MOV R0,A (F8); ADD A,R0 (28); ADD A,R0 (28); JMP @A+DPTR (73)
        # Or 2-byte SJMP/AJMP dispatch idiom:
        #   MOV DPTR,#tbl (90 hi lo); ADD A,0xE0 (25 E0) or RL A (23); JMP @A+DPTR (73)
        tbl_pc = None
        stride = None
        max_n = 64
        if jmp_pc >= 6 and view[jmp_pc - 6] == 0x90 and view[jmp_pc - 3:jmp_pc] == b"\xf8\x28\x28":
            tbl_pc = (view[jmp_pc - 5] << 8) | view[jmp_pc - 4]
            stride = 3
            # Check for immediate CJNE A,#N,+0; JC +3; LJMP def right before MOV DPTR,#tbl
            if jmp_pc >= 14 and view[jmp_pc - 14] == 0xB4 and view[jmp_pc - 11] == 0x40:
                max_n = view[jmp_pc - 13]
        elif jmp_pc >= 5 and view[jmp_pc - 5] == 0x90 and view[jmp_pc - 2:jmp_pc] == b"\x25\xe0":
            tbl_pc = (view[jmp_pc - 4] << 8) | view[jmp_pc - 3]
            stride = 2
            if jmp_pc >= 13 and view[jmp_pc - 13] == 0xB4 and view[jmp_pc - 10] == 0x40:
                max_n = view[jmp_pc - 12]
        elif jmp_pc >= 4 and view[jmp_pc - 4] == 0x90 and view[jmp_pc - 1] == 0x23:
            tbl_pc = (view[jmp_pc - 3] << 8) | view[jmp_pc - 2]
            stride = 2
        elif jmp_pc + 4 <= len(view) and view[jmp_pc + 1] == 0x02:
            # Fallback: inline 0x02 LJMP sequence immediately after 0x73
            tbl_pc = (jmp_pc + 1) & 0xFFFF
            stride = 3

        if tbl_pc is None or stride is None or max_n == 0:
            return None

        entries = []
        pos = tbl_pc
        for idx in range(min(max_n, 64)):
            if pos + stride > len(view):
                break
            if stride == 3:
                if view[pos] != 0x02:
                    break
                target = (view[pos + 1] << 8) | view[pos + 2]
            else:
                op = view[pos]
                if op == 0x80:
                    rel = view[pos + 1] - 256 if view[pos + 1] >= 128 else view[pos + 1]
                    target = (pos + 2 + rel) & 0xFFFF
                elif (op & 0x1F) == 0x01:
                    target = ((pos + 2) & 0xF800) | ((op & 0xE0) << 3) | view[pos + 1]
                else:
                    break
            entries.append({
                "index": idx,
                "slot_pc": hex16(pos),
                "target": hex16(target),
                "target_int": target,
            })
            pos += stride

        if not entries:
            return None
        return {
            "jmp_pc": hex16(jmp_pc),
            "table_pc": hex16(tbl_pc),
            "stride": stride,
            "entry_count": len(entries),
            "entries": entries,
        }

    def _traverse_synchronized(self, seeds):
        """BFS recursive descent with Keil ?C?LSTKXDATA / ?C?CCASE / ?C?ICASE sync."""
        queue = deque()
        seen = set()
        for node in seeds:
            if node not in seen:
                seen.add(node)
                queue.append(node)

        while queue:
            bank, pc = queue.popleft()
            if (bank, pc) in self.instructions:
                continue
            view = self._view_for(bank)
            if self._is_padding_run(view, pc):
                continue
            ins = DEEP.decode_mcs51(view, pc)
            self.instructions[(bank, pc)] = ins
            if ins["flow"] in ("invalid", "reserved"):
                continue

            nxt_pc = (pc + ins["length"]) & 0xFFFF

            # 1. Keil ?C?LSTKXDATA (0x2F4D): consumes 4 inline constant bytes, resumes at pc+7!
            if (
                self.keil_lstkxdata is not None
                and ins["flow"] == "call"
                and ins["target"] == self.keil_lstkxdata
                and nxt_pc + 4 <= len(view)
            ):
                inline4 = bytes(view[nxt_pc:nxt_pc + 4])
                self.lstkxdata_sites[(bank, pc)] = inline4
                self._record_edge(
                    (bank, pc),
                    DEEP.canonical_node(0, self.keil_lstkxdata),
                    "call",
                    seen,
                    queue,
                )
                resume = DEEP.canonical_node(bank, (nxt_pc + 4) & 0xFFFF)
                self._record_edge((bank, pc), resume, "fallthrough", seen, queue)
                continue

            # 2. Keil ?C?CCASE (0x2FA8): 8-bit inline switch table, NO fallthrough to pc+3!
            if (
                self.keil_ccase is not None
                and ins["flow"] == "call"
                and ins["target"] == self.keil_ccase
            ):
                tbl = DEEP.parse_keil_ccase_table(view, nxt_pc, max_entries=256)
                self.ccase_tables[(bank, pc)] = tbl
                for row in tbl["entries"]:
                    dst = DEEP.canonical_node(bank, row["target_int"])
                    self._record_edge((bank, pc), dst, "ccase_case", seen, queue)
                if tbl["default_target_int"] is not None:
                    dst = DEEP.canonical_node(bank, tbl["default_target_int"])
                    self._record_edge((bank, pc), dst, "ccase_default", seen, queue)
                continue

            # 3. Keil ?C?ICASE (0x2FCE): 16-bit inline switch table, NO fallthrough to pc+3!
            if (
                self.keil_icase is not None
                and ins["flow"] == "call"
                and ins["target"] == self.keil_icase
            ):
                tbl = parse_keil_icase_table(view, nxt_pc, max_entries=256)
                self.icase_tables[(bank, pc)] = tbl
                for row in tbl["entries"]:
                    dst = DEEP.canonical_node(bank, row["target_int"])
                    self._record_edge((bank, pc), dst, "icase_case", seen, queue)
                if tbl["default_target_int"] is not None:
                    dst = DEEP.canonical_node(bank, tbl["default_target_int"])
                    self._record_edge((bank, pc), dst, "icase_default", seen, queue)
                continue

            # 4. Keil JMP @A+DPTR (0x73) inline LJMP/SJMP/AJMP jump table resolution.
            if ins["flow"] == "indirect_jump":
                jtbl = self._resolve_jmp_a_dptr_table(view, bank, pc)
                if jtbl is not None:
                    self.jmptbl_tables[(bank, pc)] = jtbl
                    for row in jtbl["entries"]:
                        dst = DEEP.canonical_node(bank, row["target_int"])
                        self._record_edge((bank, pc), dst, "jmptbl_case", seen, queue)
                continue

            # 5. Far veneer call / tail-jump redirection.
            if ins["flow"] in ("call", "uncond_jump") and ins["target"] in self.veneers:
                v = self.veneers[ins["target"]]
                dst = DEEP.canonical_node(v["bank"], v["target_int"])
                edge_kind = "far_call" if ins["flow"] == "call" else "far_jump"
                self._record_edge((bank, pc), dst, edge_kind, seen, queue)
                if ins["flow"] == "call":
                    self._record_edge(
                        (bank, pc), DEEP.canonical_node(bank, nxt_pc), "fallthrough", seen, queue
                    )
                continue

            # 5. Standard MCS-51 control flow.
            if ins["flow"] == "fallthrough":
                self._record_edge(
                    (bank, pc), DEEP.canonical_node(bank, nxt_pc), "fallthrough", seen, queue
                )
            elif ins["flow"] == "uncond_jump":
                self._record_edge(
                    (bank, pc), DEEP.canonical_node(bank, ins["target"]), "jump", seen, queue
                )
            elif ins["flow"] == "cond_jump":
                self._record_edge(
                    (bank, pc), DEEP.canonical_node(bank, ins["target"]), "branch", seen, queue
                )
                self._record_edge(
                    (bank, pc), DEEP.canonical_node(bank, nxt_pc), "fallthrough", seen, queue
                )
            elif ins["flow"] == "call":
                self._record_edge(
                    (bank, pc), DEEP.canonical_node(bank, ins["target"]), "call", seen, queue
                )
                self._record_edge(
                    (bank, pc), DEEP.canonical_node(bank, nxt_pc), "fallthrough", seen, queue
                )

    def _assign_function_bodies(self):
        """Partition decoded instructions into owning functions via intra-function CFG flood-fill."""
        # Prioritize far-veneer & named entries before discovered internal call targets.
        ordered_entries = sorted(
            (n for n in self.function_entries if n in self.instructions),
            key=lambda n: (
                0 if any(t.startswith(("far_veneer:", "ec_bank", "event:", "state:")) for t in self.function_entries[n]) else 1,
                n[0],
                n[1],
            ),
        )
        entry_set = set(ordered_entries)

        for entry in ordered_entries:
            q = deque([entry])
            local_seen = {entry}
            while q:
                cur = q.popleft()
                if cur not in self.instructions:
                    continue
                if cur != entry and cur in entry_set:
                    # Tail-jump into another function entry: record as tail-call, do not absorb.
                    continue
                self.func_insns[entry].add(cur)
                if cur not in self.insn_owner:
                    self.insn_owner[cur] = entry
                for db, dp, kind in self.edges.get(cur, ()):
                    nxt = (db, dp)
                    if kind in ("fallthrough", "branch", "ccase_case", "ccase_default", "icase_case", "icase_default", "jmptbl_case"):
                        if nxt not in local_seen and nxt not in entry_set:
                            local_seen.add(nxt)
                            q.append(nxt)
                    elif kind == "jump":
                        if nxt in entry_set and nxt != entry:
                            continue
                        if db == entry[0] and nxt not in local_seen:
                            local_seen.add(nxt)
                            q.append(nxt)

    def _extract_ascii_string(self, bank, addr):
        """Read a printable NUL-terminated ASCII string from CODE space (len >= 4)."""
        view = self._view_for(bank)
        if not (0 <= addr < len(view)):
            return None
        end = view.find(0, addr, min(len(view), addr + 96))
        if end == -1 or end - addr < 4:
            return None
        raw = bytes(view[addr:end])
        # Allow leading newline (as in '\nthermal trip protect') and printable ASCII.
        if all(b == 0x0A or 0x20 <= b <= 0x7E for b in raw):
            s = raw.decode("ascii").strip()
            if len(s) >= 4 and any(ch.isalpha() for ch in s):
                return s
        return None

    def _analyze_functions_and_callgraph(self):
        """Resolve cross-bank callgraph edges, XDATA/EC-RAM accesses, strings, and SFRs per function."""
        for fn_node, insn_nodes in sorted(self.func_insns.items()):
            fn_bank, fn_pc = fn_node
            # Walk instructions in PC order inside basic blocks for DPTR & register propagation.
            sorted_nodes = sorted(insn_nodes, key=lambda n: n[1])
            dptr = None
            regs = {}  # R1, R2, R3, A, DPH, DPL -> val
            addc_hi = None

            # Precompute join points inside this function to reset linear state at merge points.
            in_deg = Counter()
            for n in insn_nodes:
                for db, dp, kind in self.edges.get(n, ()):
                    if (db, dp) in insn_nodes and kind in ("fallthrough", "branch", "jump", "ccase_case", "ccase_default", "icase_case", "icase_default", "jmptbl_case"):
                        in_deg[(db, dp)] += 1

            for node in sorted_nodes:
                bank, pc = node
                ins = self.instructions[node]
                f_off = DEEP.bank_pc_to_file_offset(bank, pc)
                if in_deg[node] > 1 or node == fn_node:
                    dptr = None
                    regs.clear()
                    addc_hi = None

                # Direct SFR reads / writes (excluding core DPTR/SP/PSW/ACC/B).
                sfr_r = sorted(s for s in set(ins["sfr_reads"]) if s not in CORE_DATA_SFRS)
                sfr_w = sorted(s for s in set(ins["sfr_writes"]) if s not in CORE_DATA_SFRS)
                if sfr_r or sfr_w:
                    self.func_sfrs[fn_node].append({
                        "pc": hex16(pc),
                        "file_offset": hex(f_off),
                        "sfr_reads": [hex8(s) for s in sfr_r],
                        "sfr_writes": [hex8(s) for s in sfr_w],
                        "instruction": ins["text"],
                    })

                # Track DPTR & register immediates.
                if ins["imm_dptr"] is not None:
                    dptr = ins["imm_dptr"]
                    regs["DPH"] = (dptr >> 8) & 0xFF
                    regs["DPL"] = dptr & 0xFF
                    addc_hi = None
                elif ins["opcode"] == 0xA3 and dptr is not None:
                    dptr = (dptr + 1) & 0xFFFF
                    regs["DPH"] = (dptr >> 8) & 0xFF
                    regs["DPL"] = dptr & 0xFF
                elif ins["direct_imm"] is not None and ins["opcode"] == 0x75:
                    da, dv = ins["direct_imm"]
                    if da == 0x82:
                        regs["DPL"] = dv
                        dptr = ((regs["DPH"] << 8) | dv) if "DPH" in regs else None
                    elif da == 0x83:
                        regs["DPH"] = dv
                        dptr = ((dv << 8) | regs["DPL"]) if "DPL" in regs else None
                elif ins["opcode"] == 0x34:
                    addc_hi = int(ins["bytes"][2:4], 16)
                elif ins["opcode"] == 0xF5 and ins["bytes"].startswith("f583"):
                    if addc_hi is not None:
                        self.func_computed_pages[fn_node].add(addc_hi << 8)
                    dptr = None
                    regs.pop("DPH", None)
                    addc_hi = None
                elif ins["opcode"] == 0xF5 and ins["bytes"].startswith("f582"):
                    dptr = None
                    regs.pop("DPL", None)

                if ins["reg_imm"] is not None:
                    rname, rval = ins["reg_imm"]
                    regs[rname] = rval
                elif ins["opcode"] == 0xE4:
                    regs["A"] = 0

                # Track direct MOVX XDATA accesses.
                if ins["xdata_op"] in ("read_dptr", "write_dptr") and dptr is not None:
                    self._record_xdata_access(
                        fn_node,
                        dptr,
                        "read" if ins["xdata_op"] == "read_dptr" else "write",
                        pc,
                        f_off,
                        ins["text"],
                        width=1,
                    )

                # Track Keil ?C?LSTKXDATA (4-byte inline XDATA write) and ?C?LSTXDATA (4-byte reg XDATA write).
                if (bank, pc) in self.lstkxdata_sites and dptr is not None:
                    raw4 = self.lstkxdata_sites[(bank, pc)]
                    for delta in range(4):
                        self._record_xdata_access(
                            fn_node,
                            (dptr + delta) & 0xFFFF,
                            "write",
                            pc,
                            f_off,
                            f"LCALL 0x2f4d ; inline4=0x{raw4.hex()}",
                            width=4,
                            inline_const=raw4.hex(),
                        )
                    dptr = (dptr + 4) & 0xFFFF
                elif ins["flow"] == "call" and ins["target"] == KEIL_LSTXDATA_ADDR and dptr is not None:
                    for delta in range(4):
                        self._record_xdata_access(
                            fn_node,
                            (dptr + delta) & 0xFFFF,
                            "write",
                            pc,
                            f_off,
                            "LCALL 0x2f41 ; 4B XDATA store",
                            width=4,
                        )
                    dptr = (dptr + 4) & 0xFFFF

                # Detect CODE string references passed via R3=0xFF, R2:R1 -> logger (0xD867) or generic pointer.
                if regs.get("R3") == 0xFF and "R2" in regs and "R1" in regs:
                    s_addr = (regs["R2"] << 8) | regs["R1"]
                    txt = self._extract_ascii_string(bank, s_addr)
                    if txt is not None:
                        rec = {"pc": hex16(pc), "str_addr": hex16(s_addr), "text": txt}
                        if rec not in self.func_strings[fn_node]:
                            self.func_strings[fn_node].append(rec)

                # Record function-to-function callgraph edges (including cross-bank far veneers).
                for db, dp, kind in self.edges.get(node, ()):
                    if kind in ("call", "far_call", "far_jump"):
                        dst_fn = (db, dp)
                        if dst_fn not in self.func_insns:
                            dst_fn = self.insn_owner.get(dst_fn, dst_fn)
                        v_site = (
                            ins["target"]
                            if kind in ("far_call", "far_jump") and ins["target"] in self.veneers
                            else None
                        )
                        self.func_callees[fn_node].add((dst_fn, kind, v_site))
                        self.func_callers[dst_fn].add((fn_node, kind, v_site))
                    elif kind == "jump" and (db, dp) in self.func_insns and (db, dp) != fn_node:
                        self.func_callees[fn_node].add(((db, dp), "tail_jump", None))
                        self.func_callers[(db, dp)].add((fn_node, "tail_jump", None))

                if ins["flow"] == "call":
                    dptr = None
                    regs.clear()
                    addc_hi = None

    def _record_xdata_access(self, fn_node, addr, access, pc, f_off, text, width=1, inline_const=None):
        ec_map = xdata_to_ec_bank_reg(addr)
        entry = {
            "pc": hex16(pc),
            "file_offset": hex(f_off),
            "xdata": hex16(addr),
            "access": access,
            "width": width,
            "instruction": text,
        }
        if inline_const is not None:
            entry["inline_const"] = inline_const
        if ec_map is not None:
            ec_bank, ec_reg, backing = ec_map
            entry["ec_bank"] = ec_bank
            entry["ec_reg"] = hex8(ec_reg)
            entry["ec_backing"] = backing
            entry.update(lookup_octool_ec_register(ec_bank, ec_reg))
        self.func_xdata[fn_node].append(entry)

    def _trace_ec_dispatcher_to_target_banks(self):
        """Map EC Bank 0..4 ?C?CCASE / read-handler cases that dispatch into Banks 4, 5, 6."""
        routes = []
        for (ec_bank, op), disp_pc in sorted(EC_BANK_DISPATCHERS.items()):
            disp_fn = DEEP.canonical_node(1, disp_pc)
            # Check direct ?C?CCASE table inside this dispatcher (Bank 0/1/2/4 writes & Bank 4 read).
            for (b, cpc), tbl in sorted(self.ccase_tables.items()):
                if (b, cpc) not in self.func_insns.get(disp_fn, set()):
                    continue
                for row in tbl["entries"]:
                    reg_val = int(row["case_value"], 16)
                    # Follow short basic block from case target to see if it invokes a Bank 4/5/6 veneer.
                    cur = DEEP.canonical_node(b, row["target_int"])
                    visited = set()
                    steps = 0
                    while cur in self.instructions and cur not in visited and steps < 24:
                        visited.add(cur)
                        steps += 1
                        ins = self.instructions[cur]
                        if ins["flow"] in ("call", "uncond_jump") and ins["target"] in self.veneers:
                            v = self.veneers[ins["target"]]
                            if v["bank"] in self.focus_banks:
                                routes.append({
                                    "ec_bank": ec_bank,
                                    "op": op,
                                    "ec_reg": hex8(reg_val),
                                    "dispatcher": hex16(disp_pc),
                                    "case_pc": row["target"],
                                    "veneer": hex16(ins["target"]),
                                    "target_bank": v["bank"],
                                    "target_pc": v["target"],
                                    "transfer": ins["flow"],
                                    **lookup_octool_ec_register(ec_bank, reg_val),
                                })
                        falls = [e for e in self.edges.get(cur, ()) if e[2] in ("fallthrough", "jump")]
                        if len(falls) != 1 or ins["flow"] in ("ret", "reti"):
                            break
                        cur = (falls[0][0], falls[0][1])

            # Also record direct far calls/jumps from read/write dispatchers without ?C?CCASE.
            for callee_fn, kind, v_site in sorted(self.func_callees.get(disp_fn, ())):
                if callee_fn[0] in self.focus_banks:
                    routes.append({
                        "ec_bank": ec_bank,
                        "op": op,
                        "ec_reg": "conditional_dispatch",
                        "dispatcher": hex16(disp_pc),
                        "case_pc": None,
                        "veneer": hex16(v_site) if v_site is not None else None,
                        "target_bank": callee_fn[0],
                        "target_pc": hex16(callee_fn[1]),
                        "transfer": kind,
                        "matched_octool_ec_new": False,
                        "octool_name": None,
                        "domain": None,
                        "octool_source": None,
                    })
        # Deduplicate cleanly.
        seen = set()
        uniq = []
        for r in routes:
            key = (r["ec_bank"], r["op"], r["ec_reg"], r["veneer"], r["target_bank"], r["target_pc"])
            if key not in seen:
                seen.add(key)
                uniq.append(r)
        self.ec_dispatcher_bank_routes = uniq

    def _compute_transitive_sfr_and_helpers(self, fn_node, max_depth=3):
        """BFS over callee graph to gather transitive SFR ops and named common helpers."""
        visited = {fn_node}
        q = deque([(fn_node, 0)])
        trans_sfrs = defaultdict(set)  # sfr_int -> set of helper_pc_hex
        called_helpers = []
        while q:
            cur, depth = q.popleft()
            if depth > 0:
                if cur[0] == 0 and cur[1] in COMMON_HELPER_TAGS:
                    dom, hname = COMMON_HELPER_TAGS[cur[1]]
                    called_helpers.append({
                        "pc": hex16(cur[1]),
                        "domain": dom,
                        "role": hname,
                        "depth": depth,
                    })
                for ev in self.func_sfrs.get(cur, ()):
                    for s_hex in ev["sfr_reads"] + ev["sfr_writes"]:
                        trans_sfrs[int(s_hex, 16)].add(f"b{cur[0]}:{hex16(cur[1])}")
            if depth >= max_depth:
                continue
            for callee_fn, _, _ in self.func_callees.get(cur, ()):
                if callee_fn not in visited:
                    visited.add(callee_fn)
                    q.append((callee_fn, depth + 1))
        return trans_sfrs, called_helpers

    def _tag_function_domains(self, fn_node, direct_sfrs, trans_sfrs, called_helpers, ec_accesses, strings):
        """Assign deterministic multi-signal domain tags with exact bytecode evidence."""
        tags = defaultdict(list)

        # 1. String evidence (strongest semantic indicator).
        for s_rec in strings:
            low = s_rec["text"].lower()
            for domain, needles in STRING_DOMAIN_RULES:
                if any(n in low for n in needles):
                    tags[domain].append(f"string:{s_rec['text']!r}@{s_rec['str_addr']}")

        # 2. Vtable / provenance evidence (known firmware tables).
        v_site = self.veneer_by_target.get(fn_node)
        if v_site is not None:
            for pref in self.pointer_table_refs.get(v_site, ()):
                toff = int(pref["table_offset"], 16)
                if 0x929D <= toff <= 0x92EB:
                    tags["vrm"].append(f"vtable_929e:{pref['table_offset']}")
                elif 0xD717 <= toff <= 0xD72B:
                    tags["clkgen_rf_aux"].append(f"vtable_d717:{pref['table_offset']}")
                elif 0xA41A <= toff <= 0xA4B5:
                    tags["gpio_pinctrl"].append(f"pinctrl_table_a40d:{pref['table_offset']}")

        # 3. EC RAM Bank 0..4 OCTool map evidence.
        for acc in ec_accesses:
            if acc.get("domain"):
                tags[acc["domain"]].append(
                    f"ecram:EC[{acc['ec_bank']},{acc['ec_reg']}]({acc['octool_name']}:{acc['access']})"
                )

        # 4. Direct XDATA MMIO channel evidence (0x1000..0x10FF, 0x1500..0x15FF, 0x0000..0x01FF).
        for acc in self.func_xdata.get(fn_node, ()):
            addr = int(acc["xdata"], 16)
            if 0x1000 <= addr <= 0x10FF or 0x1500 <= addr <= 0x15FF:
                tags["fan_pwm_dac"].append(f"mmio:{acc['xdata']}({acc['access']})")
            elif 0x0000 <= addr <= 0x01FF:
                tags["gpio_pinctrl"].append(f"gpio_mmio:{acc['xdata']}({acc['access']})")
            elif 0x0200 <= addr <= 0x03FF:
                tags["thermal"].append(f"sensor_mmio:{acc['xdata']}({acc['access']})")

        # 5. Direct & transitive SFR evidence.
        for sfr_int in sorted(direct_sfrs):
            if sfr_int in SFR_DOMAIN_HINTS:
                dom, label = SFR_DOMAIN_HINTS[sfr_int]
                tags[dom].append(f"direct_sfr:{hex8(sfr_int)}({label})")
        for sfr_int, sources in sorted(trans_sfrs.items()):
            if sfr_int in SFR_DOMAIN_HINTS:
                dom, label = SFR_DOMAIN_HINTS[sfr_int]
                tags[dom].append(f"transitive_sfr:{hex8(sfr_int)}({label})<-{sorted(sources)[0]}")

        # 6. Called common helper roles.
        for h in called_helpers:
            if h["domain"] != "logger":
                tags[h["domain"]].append(f"helper:{h['role']}@{h['pc']}(d={h['depth']})")

        # Deduplicate evidence lists while keeping order.
        clean = {}
        for dom, evs in sorted(tags.items()):
            seen_e = set()
            dedup = []
            for e in evs:
                if e not in seen_e:
                    seen_e.add(e)
                    dedup.append(e)
            clean[dom] = dedup[:12]
        return clean

    def analyze(self):
        self._scan_veneer_pointer_tables()
        seeds = self._collect_initial_seeds()
        self._traverse_synchronized(seeds)
        self._assign_function_bodies()
        self._analyze_functions_and_callgraph()
        self._trace_ec_dispatcher_to_target_banks()

        # Build Bank-to-Bank callgraph matrix across all 6 code spaces (Common 0 + Banks 1,4,5,6,7).
        bank_matrix = defaultdict(int)
        for src_fn, outs in self.func_callees.items():
            for dst_fn, kind, _ in outs:
                bank_matrix[f"bank{src_fn[0]}->bank{dst_fn[0]}:{kind}"] += 1

        # Build detailed per-bank reports for focus_banks (default: Banks 4, 5, 6).
        banks_report = {}
        ec_ram_summary = defaultdict(lambda: {
            "reads": 0, "writes": 0, "functions": set(), "octool": None, "xdata_samples": set()
        })
        handler_tag_index = defaultdict(list)

        for bank in self.focus_banks:
            bank_fns = sorted(
                fn for fn in self.func_insns if fn[0] == bank
            )
            bank_veneers = [
                (site, v) for site, v in sorted(self.veneers.items()) if v["bank"] == bank
            ]
            fn_records = []
            bank_direct_sfrs = Counter()
            bank_trans_sfrs = Counter()
            bank_tag_counts = Counter()

            for fn_node in bank_fns:
                _, entry_pc = fn_node
                v_site = self.veneer_by_target.get(fn_node)
                insns = self.func_insns[fn_node]
                ec_accs = [a for a in self.func_xdata.get(fn_node, ()) if "ec_bank" in a]
                direct_sfr_set = {
                    int(s, 16)
                    for ev in self.func_sfrs.get(fn_node, ())
                    for s in ev["sfr_reads"] + ev["sfr_writes"]
                }
                for s in direct_sfr_set:
                    bank_direct_sfrs[s] += 1

                trans_sfrs, called_helpers = self._compute_transitive_sfr_and_helpers(fn_node)
                for s in trans_sfrs:
                    bank_trans_sfrs[s] += 1

                strings = self.func_strings.get(fn_node, [])
                tag_evidence = self._tag_function_domains(
                    fn_node, direct_sfr_set, trans_sfrs, called_helpers, ec_accs, strings
                )
                tags = sorted(tag_evidence.keys())
                for t in tags:
                    bank_tag_counts[t] += 1
                    handler_tag_index[t].append({
                        "bank": bank,
                        "entry_pc": hex16(entry_pc),
                        "veneer": hex16(v_site) if v_site is not None else None,
                        "evidence": tag_evidence[t][:4],
                    })

                for acc in ec_accs:
                    key = (acc["ec_bank"], int(acc["ec_reg"], 16))
                    bucket = ec_ram_summary[key]
                    if acc["access"] == "read":
                        bucket["reads"] += 1
                    else:
                        bucket["writes"] += 1
                    bucket["functions"].add(f"b{bank}:{hex16(entry_pc)}")
                    bucket["xdata_samples"].add(acc["xdata"])
                    if bucket["octool"] is None:
                        bucket["octool"] = lookup_octool_ec_register(key[0], key[1])

                callers_list = sorted(
                    {
                        (
                            f"b{cfn[0]}:{hex16(cfn[1])}",
                            kind,
                            hex16(vs) if vs is not None else None,
                        )
                        for cfn, kind, vs in self.func_callers.get(fn_node, ())
                    }
                )
                callees_list = sorted(
                    {
                        (
                            f"b{dfn[0]}:{hex16(dfn[1])}",
                            kind,
                            hex16(vs) if vs is not None else None,
                        )
                        for dfn, kind, vs in self.func_callees.get(fn_node, ())
                    }
                )
                ptrs = self.pointer_table_refs.get(v_site, []) if v_site is not None else []

                fn_records.append({
                    "entry_pc": hex16(entry_pc),
                    "file_offset": hex(DEEP.bank_pc_to_file_offset(bank, entry_pc)),
                    "veneer": hex16(v_site) if v_site is not None else None,
                    "provenance": sorted(self.function_entries.get(fn_node, set())),
                    "instruction_count": len(insns),
                    "byte_count": sum(self.instructions[n]["length"] for n in insns),
                    "incoming_callers": [
                        {"from": a, "kind": k, "veneer": vs} for a, k, vs in callers_list
                    ],
                    "pointer_table_refs": ptrs,
                    "outgoing_callees": [
                        {"to": a, "kind": k, "veneer": vs} for a, k, vs in callees_list
                    ],
                    "direct_sfrs": [
                        {"sfr": hex8(s), "name": DEEP.sfr_label(s)} for s in sorted(direct_sfr_set)
                    ],
                    "transitive_sfrs": [
                        {
                            "sfr": hex8(s),
                            "name": DEEP.sfr_label(s),
                            "via": sorted(trans_sfrs[s])[:4],
                        }
                        for s in sorted(trans_sfrs)
                    ],
                    "ec_ram_accesses": ec_accs,
                    "xdata_access_count": len(self.func_xdata.get(fn_node, ())),
                    "computed_xdata_pages": [hex16(p) for p in sorted(self.func_computed_pages.get(fn_node, ()))],
                    "strings": strings,
                    "domain_tags": tags,
                    "tag_evidence": tag_evidence,
                })

            # Measure real code vs zero/0xFF padding occupancy in this 16 KiB bank.
            raw_bank = self.mbec[bank * 0x4000:(bank + 1) * 0x4000]
            zero_bytes = raw_bank.count(0x00)
            ff_bytes = raw_bank.count(0xFF)
            decoded_bytes = sum(
                ins["length"] for (b, _), ins in self.instructions.items() if b == bank
            )
            decoded_insns = sum(1 for (b, _) in self.instructions if b == bank)
            resolved_veneers = sum(
                1
                for site, v in bank_veneers
                if self.func_callers.get((bank, v["target_int"])) or self.pointer_table_refs.get(site)
            )

            banks_report[f"bank{bank}"] = {
                "bank": bank,
                "file_window": f"{hex(bank * 0x4000)}..{hex((bank + 1) * 0x4000 - 1)}",
                "code_window": "0x4000..0x7fff",
                "view_sha256": sha256_hex(self.views[bank]),
                "raw_zero_bytes": zero_bytes,
                "raw_ff_bytes": ff_bytes,
                "non_padding_bytes": 16384 - max(zero_bytes, ff_bytes),
                "decoded_instructions": decoded_insns,
                "decoded_bytes": decoded_bytes,
                "far_veneer_count": len(bank_veneers),
                "resolved_veneer_count": resolved_veneers,
                "unresolved_veneer_count": len(bank_veneers) - resolved_veneers,
                "function_count": len(fn_records),
                "direct_sfr_census": {
                    hex8(s): {"name": DEEP.sfr_label(s), "function_count": c}
                    for s, c in sorted(bank_direct_sfrs.items())
                },
                "transitive_sfr_census": {
                    hex8(s): {"name": DEEP.sfr_label(s), "function_count": c}
                    for s, c in sorted(bank_trans_sfrs.items())
                },
                "domain_tag_counts": dict(sorted(bank_tag_counts.items())),
                "functions": fn_records,
            }

        # Aggregate EC RAM Bank 0..4 table across focus banks.
        ec_ram_registers = []
        for (ec_b, ec_r), info in sorted(ec_ram_summary.items()):
            ec_ram_registers.append({
                "ec_bank": ec_b,
                "ec_reg": hex8(ec_r),
                "reads": info["reads"],
                "writes": info["writes"],
                "xdata_addresses": sorted(info["xdata_samples"]),
                "accessed_by_functions": sorted(info["functions"]),
                **info["octool"],
            })

        matched_count = sum(1 for r in ec_ram_registers if r["matched_octool_ec_new"])

        return {
            "schema": SCHEMA_VERSION,
            "hardware_accessed": False,
            "source": self.source_meta,
            "focus_banks": list(self.focus_banks),
            "keil_sync": {
                "lstkxdata_0x2f4d_active": self.keil_lstkxdata is not None,
                "lstkxdata_inline4_sites": len(self.lstkxdata_sites),
                "ccase_0x2fa8_active": self.keil_ccase is not None,
                "ccase_tables_decoded": len(self.ccase_tables),
                "icase_0x2fce_active": self.keil_icase is not None,
                "icase_tables_decoded": len(self.icase_tables),
                "jmptbl_73_tables_decoded": len(self.jmptbl_tables),
                "ccase_summary": [
                    {
                        "bank": b,
                        "call_pc": hex16(cpc),
                        "entries": tbl["entry_count"],
                        "default": tbl["default_target"],
                    }
                    for (b, cpc), tbl in sorted(self.ccase_tables.items())
                ],
                "icase_summary": [
                    {
                        "bank": b,
                        "call_pc": hex16(cpc),
                        "entries": tbl["entry_count"],
                        "default": tbl["default_target"],
                    }
                    for (b, cpc), tbl in sorted(self.icase_tables.items())
                ],
                "jmptbl_summary": [
                    {
                        "bank": b,
                        "jmp_pc": tbl["jmp_pc"],
                        "table_pc": tbl["table_pc"],
                        "stride": tbl["stride"],
                        "entries": tbl["entry_count"],
                    }
                    for (b, _), tbl in sorted(self.jmptbl_tables.items())
                ],
            },
            "callgraph_summary": {
                "total_far_veneers": len(self.veneers),
                "total_decoded_instructions": len(self.instructions),
                "total_functions": len(self.func_insns),
                "pointer_table_veneers_resolved": len(self.pointer_table_refs),
                "bank_edge_matrix": dict(sorted(bank_matrix.items())),
            },
            "ec_ram_bank0_4_map": {
                "backing_model": {
                    "bank_selector": "EC[*, 0xFF] <-> XDATA[0xF4FF] (valid 0..4; >=5 logs BankErr)",
                    "bank0": "XDATA[0xF400..0xF4FF] (RD 0xBA10, WR 0x89FA)",
                    "bank1": "XDATA[0xF500..0xF5FF] (RD 0xBEA5, WR 0x8695)",
                    "bank2": "XDATA[0xF600..0xF6FF] (RD 0xBBF2, WR 0x31C9)",
                    "bank3": "XDATA[0xF700..0xF7FF] (RD 0xD8E0, WR 0x8857)",
                    "bank4": "Virtualized VRM store XDATA[0xF000..0xF0FF] (RD 0x3DDD, WR 0x3BB8; 0x00=0xF01F, 0x02=0xF048, 0x17..0x1E=0xF020+8*rail)",
                },
                "distinct_registers_in_focus_banks": len(ec_ram_registers),
                "matched_octool_ec_new_count": matched_count,
                "firmware_only_count": len(ec_ram_registers) - matched_count,
                "dispatcher_routes_into_focus_banks": self.ec_dispatcher_bank_routes,
                "registers": ec_ram_registers,
            },
            "sfr_and_domain_handlers": {
                tag: {
                    "count": len(rows),
                    "handlers": rows,
                }
                for tag, rows in sorted(handler_tag_index.items())
            },
            "banks": banks_report,
            "hardware_bound_limits": {
                "hardware_accessed": False,
                "hardware_measured": False,
                "physical_pin_verified": False,
                "board_net_verified": False,
                "pwm_or_dac_verified": False,
                "physical_units_verified": False,
                "timer_frequency_hz": None,
                "elapsed_service_time_ms": None,
                "sfr86_bit1_divider_verified": False,
            },
        }


# ---------------------------------------------------------------------------
# Ghidra 12.1.4 MCS-51 Banks 4/5/6 Headless Bundle & Symbol-Aware Verifier
# ---------------------------------------------------------------------------

GHIDRA_BANKS456_JAVA = """// Ghidra 12.1.4 headless MCS-51 (8051:BE:16:default) exporter for WRX90E EC Banks 4/5/6.
// Exports SLEIGH seed instruction bytes/mnemonics + function xrefs/callees/C pseudocode.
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

public class Wrx90Banks456Study extends GhidraScript {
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
                "Usage: Wrx90Banks456Study.java <bankName> <expectedSha256> <seedsJson> <outputJson>");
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
                byte[] raw = pin.getBytes();
                seedChecks.add(rec(
                    "pc", String.format("0x%04x", off),
                    "bytes", HexFormat.of().formatHex(raw),
                    "mnemonic", pin.getMnemonicString(),
                    "instruction", pin.toString()));
            }
            if (getFunctionAt(addr) == null) {
                disassemble(addr);
                createFunction(addr, null);
            }
            targets.add(addr);
        }

        // Also include Ghidra-discovered functions in the paged bank window 0x4000..0x7FFF.
        var fnIter = currentProgram.getFunctionManager().getFunctions(true);
        while (fnIter.hasNext() && targets.size() < 768) {
            Function f = fnIter.next();
            long off = f.getEntryPoint().getOffset();
            if (off >= 0x4000 && off < 0x8000) {
                targets.add(f.getEntryPoint());
            }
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
            String cCode = (res == null || res.getDecompiledFunction() == null)
                ? "" : res.getDecompiledFunction().getC();
            functions.add(rec(
                "entry", String.format("0x%04x", entry.getOffset()),
                "name", fn.getName(),
                "in_paged_bank_window", entry.getOffset() >= 0x4000 && entry.getOffset() < 0x8000,
                "xrefs_to", xrefsTo,
                "callees", callees,
                "decompile_ok", res != null && res.decompileCompleted(),
                "pseudocode", cCode));
        }
        decomp.dispose();

        Map<String, Object> out = rec(
            "schema", "octool.r10.wrx90.ghidra.banks456.v1",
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
        println("WRX90-BANKS456 " + bankName + " seeds=" + seedChecks.size() + " functions=" + functions.size());
    }
}
"""


def emit_banks456_ghidra_bundle(analyzer, report, bundle_dir):
    """Emit Banks 4/5/6 (or focus_banks) 64 KiB views, enriched seeds, Java postScript & runner."""
    bundle_dir = bundle_dir.resolve()
    bundle_dir.mkdir(parents=True, exist_ok=True)
    views_dir = bundle_dir / "views"
    scripts_dir = bundle_dir / "scripts"
    views_dir.mkdir(exist_ok=True)
    scripts_dir.mkdir(exist_ok=True)

    common_anchors = sorted({
        *EC_BANK_DISPATCHERS.values(),
        0xBFEF, 0xC5A7, 0xD344, 0xD420, 0xD37B, 0xC6AA, 0xC0C6, 0xB260, 0xD9CC, 0xD867,
        0x2033, 0xA661, 0xA722, 0xD154,
    })

    manifest_views = {}
    seed_views = {}
    for bank in analyzer.focus_banks:
        name = f"bank{bank}"
        data = analyzer.views[bank]
        (views_dir / f"mbec-{name}.bin").write_bytes(data)
        view_sha = sha256_hex(data)
        bank_seeds = sorted({
            fn[1] for fn in analyzer.func_insns if fn[0] == bank and 0x4000 <= fn[1] < 0x8000
        } | {
            v["target_int"] for v in analyzer.veneers.values() if v["bank"] == bank
        })
        # Include only valid non-padding anchors.
        valid_common = [
            pc for pc in common_anchors
            if not analyzer._is_padding_run(analyzer.views[bank], pc)
        ]
        combined = sorted(set(bank_seeds + valid_common))
        seed_views[name] = [hex16(pc) for pc in combined]
        manifest_views[name] = {
            "bank": bank,
            "file": f"views/mbec-{name}.bin",
            "bytes": len(data),
            "sha256": view_sha,
            "bank_function_seeds": len(bank_seeds),
            "total_seeds": len(combined),
        }

    seeds_doc = {
        "schema": "octool.r10.wrx90.ghidra.banks456.seeds.v1",
        "mbec_sha256": report["source"]["mbec_sha256"],
        "language": "8051:BE:16:default",
        "views": seed_views,
    }
    (bundle_dir / "wrx90-banks456-seeds.json").write_text(
        json.dumps(seeds_doc, indent=2) + "\n", encoding="utf-8", newline="\n"
    )
    (bundle_dir / "bank-views-manifest.json").write_text(
        json.dumps(
            {"schema": "octool.r10.wrx90.ghidra.banks456.manifest.v1", "views": manifest_views},
            indent=2,
        ) + "\n",
        encoding="utf-8",
        newline="\n",
    )
    (scripts_dir / "Wrx90Banks456Study.java").write_text(
        GHIDRA_BANKS456_JAVA, encoding="utf-8", newline="\n"
    )

    runner_lines = [
        "#!/usr/bin/env bash",
        "# Run Ghidra 12.1.4 headless MCS-51 (8051:BE:16:default) on WRX90E EC Banks 4/5/6.",
        "set -euo pipefail",
        'GHIDRA_DIR="${GHIDRA_INSTALL_DIR:-build/firmware-tools/ghidra_12.1.4_PUBLIC}"',
        'BUNDLE_DIR="${1:-build/firmware-evidence/wrx90-banks456-bundle}"',
        'PROJECT_DIR="${2:-build/firmware-project/wrx90-banks456}"',
        'OUT_DIR="${3:-build/firmware-evidence/wrx90-banks456-ghidra}"',
        'mkdir -p "$PROJECT_DIR" "$OUT_DIR" build/firmware-home',
    ]
    for bank in analyzer.focus_banks:
        name = f"bank{bank}"
        view_sha = manifest_views[name]["sha256"]
        runner_lines.append(
            f'env -i PATH="$PATH" JAVA_HOME="${{JAVA_HOME:-}}" HOME="$PWD/build/firmware-home" LANG=C.UTF-8 \\\n'
            f'  "$GHIDRA_DIR/support/analyzeHeadless" "$PROJECT_DIR" "wrx90-{name}" \\\n'
            f'  -import "$BUNDLE_DIR/views/mbec-{name}.bin" -loader BinaryLoader \\\n'
            f'  -processor 8051:BE:16:default -cspec default \\\n'
            f'  -scriptPath "$BUNDLE_DIR/scripts" \\\n'
            f'  -postScript Wrx90Banks456Study.java "{name}" "{view_sha}" \\\n'
            f'  "$BUNDLE_DIR/wrx90-banks456-seeds.json" "$OUT_DIR/wrx90-deep-{name}.json" \\\n'
            f'  -analysisTimeoutPerFile 600 -max-cpu 2 \\\n'
            f'  -log "$OUT_DIR/ghidra-{name}.log" -scriptlog "$OUT_DIR/script-{name}.log"'
        )
    (bundle_dir / "run-ghidra-banks456.sh").write_text(
        "\n".join(runner_lines) + "\n", encoding="utf-8", newline="\n"
    )
    return {
        "bundle_dir": str(bundle_dir),
        "views": manifest_views,
        "java_script": "scripts/Wrx90Banks456Study.java",
        "seeds_file": "wrx90-banks456-seeds.json",
        "runner_script": "run-ghidra-banks456.sh",
    }


def ingest_banks456_ghidra_studies(analyzer, ghidra_dir):
    """Cross-verify Ghidra 12.1.4 JSON studies (exact bytes + mnemonic, symbol-aware operands)."""
    ghidra_dir = ghidra_dir.resolve()
    files = sorted(ghidra_dir.glob("wrx90-deep-bank*.json"))
    require(bool(files), f"no wrx90-deep-bank*.json files found in {ghidra_dir}")

    summary = {
        "views": {},
        "total_checked_instructions": 0,
        "exact_text_matches": 0,
        "symbolized_operand_matches": 0,
        "mismatches": [],
        "decompiled_bank_functions": {},
    }

    for path in files:
        doc = json.loads(path.read_text(encoding="utf-8"))
        require(doc.get("language") == "8051:BE:16:default", f"{path.name}: unexpected language")
        bank_name = doc["bank_view"]
        require(
            bank_name.startswith("bank") and int(bank_name[4:]) in DEEP.ACTIVE_BANKS,
            f"{path.name}: unexpected bank view {bank_name}",
        )
        bank = int(bank_name[4:])
        view = analyzer.views[bank]
        require(
            doc.get("view_sha256", "").lower() == sha256_hex(view),
            f"{path.name}: view SHA-256 mismatch for bank {bank}",
        )

        checked = 0
        for row in doc.get("seed_instructions", []):
            pc = int(row["pc"], 16)
            py_ins = DEEP.decode_mcs51(view, pc)
            gh_bytes = row["bytes"].lower()
            gh_text = row["instruction"].strip()
            gh_mnem = row.get("mnemonic", gh_text.split()[0] if gh_text else "").upper()
            checked += 1
            if py_ins["bytes"] != gh_bytes or py_ins["mnemonic"].upper() != gh_mnem:
                summary["mismatches"].append({
                    "bank_view": bank_name,
                    "pc": hex16(pc),
                    "ghidra_bytes": gh_bytes,
                    "python_bytes": py_ins["bytes"],
                    "ghidra_mnemonic": gh_mnem,
                    "python_mnemonic": py_ins["mnemonic"],
                    "ghidra_ins": gh_text,
                    "python_ins": py_ins["text"],
                })
            elif py_ins["text"] == gh_text:
                summary["exact_text_matches"] += 1
            else:
                summary["symbolized_operand_matches"] += 1

        summary["total_checked_instructions"] += checked
        decompiled_ok = 0
        in_bank_funcs = []
        for fn in doc.get("functions", []):
            entry_int = int(fn["entry"], 16)
            if 0x4000 <= entry_int < 0x8000:
                if fn.get("decompile_ok"):
                    decompiled_ok += 1
                in_bank_funcs.append({
                    "entry": hex16(entry_int),
                    "name": fn.get("name"),
                    "xrefs_to_count": len(fn.get("xrefs_to", [])),
                    "callees_count": len(fn.get("callees", [])),
                    "decompile_ok": bool(fn.get("decompile_ok")),
                    "pseudocode_lines": len(fn.get("pseudocode", "").splitlines()),
                })

        summary["views"][bank_name] = {
            "ghidra_version": doc.get("ghidra_version"),
            "view_sha256": doc.get("view_sha256"),
            "checked_seed_instructions": checked,
            "total_exported_functions": doc.get("function_count", len(doc.get("functions", []))),
            "paged_bank_functions": len(in_bank_funcs),
            "paged_bank_decompiled_ok": decompiled_ok,
        }
        summary["decompiled_bank_functions"][bank_name] = in_bank_funcs

    require(not summary["mismatches"], f"SLEIGH/Python mismatch: {summary['mismatches'][:3]}")
    return summary


# ---------------------------------------------------------------------------
# Offline --selftest (Synthetic 5-Bank 128 KiB EC Firmware, ZERO C: Writes)
# ---------------------------------------------------------------------------

def _put(buf, off, hex_str):
    raw = bytes.fromhex(hex_str)
    buf[off:off + len(raw)] = raw


def _put_ascii(buf, off, text):
    raw = text.encode("ascii") + b"\x00"
    buf[off:off + len(raw)] = raw


def _build_synthetic_5bank_ec():
    """Build a synthetic 128 KiB 5-bank EC firmware exercising far veneers, Keil
    inline helpers (?C?LSTKXDATA/?C?CCASE/?C?ICASE), EC RAM Bank 0..4 writes, and
    Fan/VRM/Thermal SFR handlers across Banks 1, 4, 5, 6, 7.
    """
    buf = bytearray([0x00] * DEEP.MBEC_SIZE)
    buf[DEEP.MBEC_ID_OFFSET:DEEP.MBEC_ID_OFFSET + len(DEEP.MBEC_ID_MARKER)] = DEEP.MBEC_ID_MARKER

    # Reset & Timer0 vectors.
    _put(buf, 0x0000, "022030")
    _put(buf, 0x000B, "02800b")
    _put(buf, 0x2030, "0299e9")
    _put(buf, 0x800B, "32")

    # Keil C51 runtime helpers with real POP DPH; POP DPL (D0 83 D0 82) signatures!
    # 0x2F41: ?C?LSTXDATA (4B store -> RET)
    _put(buf, 0x2F41, "ecf0a3edf0a3eef0a3eff022")
    # 0x2F4D: ?C?LSTKXDATA (contains D0 83 D0 82; copies 4 inline bytes)
    _put(buf, 0x2F4D, "a8828583f0d083d082e473")
    # 0x2FA8: ?C?CCASE (starts with D0 83 D0 82)
    _put(buf, 0x2FA8, "d083d082f8e473")
    # 0x2FCE: ?C?ICASE (starts with D0 83 D0 82)
    _put(buf, 0x2FCE, "d083d082f8e473")

    # Far veneers at 0x2229..0x225A covering ALL 5 active banks (1, 4, 5, 6, 7):
    #   0x2229 -> Bank 1 0x4800 (AJMP 0x2100 = 21 00)
    #   0x222E -> Bank 4 0x4100 (AJMP 0x2126 = 21 26) : EC Bank 0 & 2 PinCtrl/Fan handler
    #   0x2233 -> Bank 4 0x43BE (AJMP 0x2126 = 21 26) : Bank 4 internal ?C?CCASE handler (via 0xE675 table!)
    #   0x2238 -> Bank 5 0x5600 (AJMP 0x214B = 21 4B) : VRM driver with ?C?LSTKXDATA + Bank 4 EC write
    #   0x223D -> Bank 5 0x5700 (AJMP 0x214B = 21 4B) : VRM OV-danger handler (via 0x92A0 vtable!)
    #   0x2242 -> Bank 6 0x4300 (AJMP 0x2170 = 21 70) : RMI thermal/level handler (EC[1, 0xC1..0xC5])
    #   0x2247 -> Bank 6 0x4E00 (AJMP 0x2170 = 21 70) : EXT CLKGEN / Rf_turnoff (via 0xD718 vtable!)
    #   0x224C -> Bank 7 0x5C20 (AJMP 0x2195 = 21 95) : TMC Bank 3 slot 5 handler
    _put(buf, 0x2229, "9048002100")
    _put(buf, 0x222E, "9041002126")
    _put(buf, 0x2233, "9043be2126")
    _put(buf, 0x2238, "905600214b")
    _put(buf, 0x223D, "905700214b")
    _put(buf, 0x2242, "9043002170")
    _put(buf, 0x2247, "904e002170")
    _put(buf, 0x224C, "905c202195")

    # Common ASCII strings for tagging verification.
    _put_ascii(buf, 0xA40D, "PinCtrlOver")
    _put_ascii(buf, 0xB39D, "=id, OV danger")
    _put_ascii(buf, 0xD682, "update rmi level -> algo, action, level, value")
    _put_ascii(buf, 0xD70C, "EXT CLKGEN")
    _put_ascii(buf, 0xD7BD, "\nthermal trip protect")

    # Pointer tables in Common CODE:
    # 1. Bank-5 VRM vtable at 0x92A0: FF 22 3D
    _put(buf, 0x92A0, "ff223d")
    # 2. Bank-6 CLKGEN vtable at 0xD718: FF 22 47
    _put(buf, 0xD718, "ff2247")
    # 3. Bank-4 PinCtrl table at 0xA41A: FF 22 2E
    _put(buf, 0xA41A, "ff222e")
    # 4. Bank-4 BE16 dispatch table at 0xE675 (3 entries >= threshold): 22 2E, 22 33, 22 33
    _put(buf, 0xE675, "222e22332233")

    # Common helpers touching real SFRs (so transitive SFR tagging is tested!):
    # 0xD154: Timer0 init (writes SFR 0x86, TMOD 0x89, TL0 0x8A, TH0 0x8C, TCON 0x88)
    _put(buf, 0xD154, "438602758901758a3b758cf6d28c22")
    # 0xC6AA: SMBus master TX (toggles P1.2 = bit 0x92)
    _put(buf, 0xC6AA, "c292d29222")
    # 0xD344: GPIO pin helper (touches XDATA 0x0004 and P0)
    _put(buf, 0xD344, "9000047420f075802f22")
    # 0xD9CC: VRM descriptor lookup (reads EC[0,0xDF] = XDATA 0xF4DF)
    _put(buf, 0xD9CC, "90f4dfe022")
    # 0xD867: Serial diagnostic logger (writes SBUF 0x99)
    _put(buf, 0xD867, "f59922")

    # Common ?C?ICASE 16-bit switch at 0xD462 (must NOT decode 0x04C0 as MOV 0xC0,0x04!)
    _put(buf, 0xD462, "122fce" "d47404c0" "d47404c2" "0000d475")
    _put(buf, 0xD474, "22")
    _put(buf, 0xD475, "22")

    # Runtime startup 0x99E9: calls Bank 1, Bank 4, Bank 5, Bank 6, Bank 7, and 0xD462 (?C?ICASE).
    _put(buf, 0x99E9, "12222912222e12223812224212224c12d46222")

    # EC RAM Bank 0 Write dispatcher 0x89FA (?C?CCASE with reg 0x40 -> LJMP Bank 4 0x222E).
    _put(buf, 0x89FA, "122fa8" "8a1040" "00008a13")
    _put(buf, 0x8A10, "02222e")
    _put(buf, 0x8A13, "22")

    # EC RAM Bank 1 Write dispatcher 0x8695 (?C?CCASE with reg 0xC3 -> LJMP Bank 6 0x2242).
    _put(buf, 0x8695, "122fa8" "86a8c3" "000086ab")
    _put(buf, 0x86A8, "022242")
    _put(buf, 0x86AB, "22")

    # EC RAM Bank 2 Write dispatcher 0x31C9 (?C?CCASE with reg 0x5C -> LJMP Bank 4 0x222E).
    _put(buf, 0x31C9, "122fa8" "31dc5c" "000031df")
    _put(buf, 0x31DC, "02222e")
    _put(buf, 0x31DF, "22")

    # EC RAM Bank 4 Write dispatcher 0x3BB8 (?C?CCASE with reg 0x00 -> LCALL Bank 5 0x2238).
    _put(buf, 0x3BB8, "122fa8" "3bcc00" "00003bd0")
    _put(buf, 0x3BCC, "12223822")
    _put(buf, 0x3BD0, "22")

    # --- BANK 1 (file 0x4000..0x7FFF): CODE 0x4800 writes sibling 0x1516 & calls Bank 4 ---
    _put(buf, 0x4800, "9015167405f012222e22")

    # --- BANK 4 (file 0x10000..0x13FFF): ---
    # CODE 0x4100 (file 0x10100): PinCtrl + Fan/PWM + EC[0,0x40] + EC[2,0x5C] + calls Bank 6 & 0xD154 & 0xD344!
    _put(
        buf,
        0x10100,
        "90f4407401f0"      # MOV DPTR,#0xF440 (EC[0,0x40]); MOV A,#1; MOVX @DPTR,A
        "90f65c7402f0"      # MOV DPTR,#0xF65C (EC[2,0x5C]); MOV A,#2; MOVX @DPTR,A
        "9010527401f0"      # MOV DPTR,#0x1052 (TMC/PWM ch5); MOV A,#1; MOVX @DPTR,A
        "7bff7aa4790d12d867"  # log 'PinCtrlOver'
        "12d154"            # LCALL Timer0 init (transitive SFR 0x86/TCON/TMOD/TH0/TL0!)
        "12d344"            # LCALL GPIO pin helper (transitive P0)
        "122242"            # Cross-bank far call Bank 4 -> Bank 6 (0x4300)!
        "22",               # RET
    )
    # CODE 0x43BE (file 0x103BE): Bank 4 internal ?C?CCASE (case 0x01 -> 0x43D0 writing EC[2,0x8F])
    _put(buf, 0x103BE, "122fa8" "43d001" "000043d7")
    _put(buf, 0x103D0, "90f68f7407f022")
    _put(buf, 0x103D7, "22")

    # --- BANK 5 (file 0x14000..0x17FFF): ---
    # CODE 0x5600 (file 0x15600): VRM driver using ?C?LSTKXDATA (0x2F4D) with 4 inline bytes
    # that WOULD look like bogus `INC 0xDD; JNB P1.0` (`05 dd 30 90`) if desynchronized!
    # Writes EC Bank 4 telemetry XDATA[0xF020..0xF023] (`EC[4, 0x17..0x1A]`) + EC[4, 0x00] (`0xF01F`)!
    _put(
        buf,
        0x15600,
        "90f020122f4d"      # MOV DPTR,#0xF020; LCALL ?C?LSTKXDATA (skips 4 bytes!)
        "05dd3090"          # 4 inline bytes (trap for desync: looks like INC 0xDD; JNB 0x90!)
        "90f01f7402f0"      # MOV DPTR,#0xF01F (EC[4,0x00]); MOV A,#2; MOVX @DPTR,A
        "90f4dfe0"          # MOV DPTR,#0xF4DF (EC[0,0xDF] VRM ID); MOVX A,@DPTR
        "12d9cc"            # LCALL VRM descriptor lookup
        "12c6aa"            # LCALL SMBus master TX (transitive P1!)
        "22",               # RET
    )
    # CODE 0x5700 (file 0x15700): VRM OV-danger handler reached ONLY via 0x92A0 vtable!
    _put(
        buf,
        0x15700,
        "90f0487401f0"      # MOV DPTR,#0xF048 (EC[4,0x02] rail sel); MOV A,#1; MOVX @DPTR,A
        "7bff7ab3799d12d867"  # log '=id, OV danger'
        "22",
    )

    # --- BANK 6 (file 0x18000..0x1BFFF): ---
    # CODE 0x4300 (file 0x18300): Thermal + RMI level handler (EC[1, 0xC1..0xC3], EC[1, 0x80], direct SFR 0xC8)
    _put(
        buf,
        0x18300,
        "90f5c1e0"          # MOV DPTR,#0xF5C1 (EC[1,0xC1] RMI enable)
        "90f5c37401f0"      # MOV DPTR,#0xF5C3 (EC[1,0xC3] RMI algoIdx)
        "90f5807455f0"      # MOV DPTR,#0xF580 (EC[1,0x80] v_clamp thermal)
        "75c804"            # MOV 0xC8,#0x04 (direct Timer2/PWM SFR write in Bank 6!)
        "7bff7ad6798212d867"  # log 'update rmi level -> algo, action, level, value'
        "7bff7ad779bd12d867"  # log '\nthermal trip protect'
        "122238"            # Cross-bank far call Bank 6 -> Bank 5 (0x5600)!
        "22",
    )
    # CODE 0x4E00 (file 0x18E00): EXT CLKGEN handler reached ONLY via 0xD718 vtable!
    # Includes a Keil JMP @A+DPTR (0x73) 2-entry LJMP jump table dispatching to Bank 4 veneer 0x2233!
    _put(
        buf,
        0x18E00,
        "90f6c07403f0"      # MOV DPTR,#0xF6C0 (EC[2,0xC0] AMD OC / CLKGEN)
        "7bff7ad7790c12d867"  # log 'EXT CLKGEN'
        "b402004003024e24"  # CJNE A,#2,+0; JC +3; LJMP 0x4E24 (default)
        "904e1e"            # MOV DPTR,#0x4E1E (table pc = 0x4E1E)
        "f8282873"          # MOV R0,A; ADD A,R0; ADD A,R0; JMP @A+DPTR (at 0x4E1D!)
        "024e25"            # case 0: LJMP 0x4E25
        "024e24"            # case 1: LJMP 0x4E24
        "22"                # 0x4E24: RET
        "022233",           # 0x4E25: LJMP veneer 0x2233 -> Bank 4 0x43BE!
    )

    # --- BANK 7 (file 0x1C000..0x1FFFF): ---
    # CODE 0x5C20 (file 0x1DC20): TMC slot 5 handler writing EC[3, 0x6E..0x6F]
    _put(buf, 0x1DC20, "90f76e7401f0a37480f022")

    return bytes(buf)


def run_selftest(scratch_dir):
    """Verify synthetic 5-bank EC firmware analysis, Keil sync, EC RAM map, SFR tagging & Ghidra round-trip."""
    synth = _build_synthetic_5bank_ec()
    meta = {
        "source_kind": "synthetic_5bank_selftest",
        "mbec_sha256": sha256_hex(synth),
        "mbec_bytes": len(synth),
        "strict_pinned": False,
    }
    analyzer = Banks456Analyzer(synth, meta, focus_banks=(4, 5, 6))
    report = analyzer.analyze()

    # 1. Verify Keil synchronization prevented bogus SFR 0xDD / 0xC0 decoding!
    ks = report["keil_sync"]
    require(ks["lstkxdata_0x2f4d_active"] and ks["lstkxdata_inline4_sites"] == 1,
            f"expected 1 ?C?LSTKXDATA site, got {ks}")
    require(ks["ccase_0x2fa8_active"] and ks["ccase_tables_decoded"] == 5,
            f"expected 5 ?C?CCASE tables, got {ks}")
    require(ks["icase_0x2fce_active"] and ks["icase_tables_decoded"] == 1,
            f"expected 1 ?C?ICASE table, got {ks}")
    require(ks["jmptbl_73_tables_decoded"] == 1,
            f"expected 1 JMP @A+DPTR jump table, got {ks}")

    b5 = report["banks"]["bank5"]
    require("0xdd" not in b5["direct_sfr_census"] and "0x90" not in b5["direct_sfr_census"],
            f"?C?LSTKXDATA desync leaked bogus SFRs into Bank 5: {b5['direct_sfr_census']}")
    require("0x90" in b5["transitive_sfr_census"],
            f"expected transitive P1 (0x90) via 0xC6AA in Bank 5: {b5['transitive_sfr_census']}")

    # 2. Verify cross-bank far-veneer callgraph resolution (including pointer tables & cross-bank hops!).
    cg = report["callgraph_summary"]
    require(cg["total_far_veneers"] == 8, f"expected 8 veneers, got {cg['total_far_veneers']}")
    require(cg["pointer_table_veneers_resolved"] >= 4,
            f"expected >= 4 pointer-table veneers, got {cg['pointer_table_veneers_resolved']}")
    mat = cg["bank_edge_matrix"]
    require(mat.get("bank4->bank6:far_call", 0) == 1, f"missing Bank 4 -> Bank 6 far call: {mat}")
    require(mat.get("bank6->bank5:far_call", 0) == 1, f"missing Bank 6 -> Bank 5 far call: {mat}")
    require(mat.get("bank6->bank4:far_jump", 0) == 1, f"missing Bank 6 -> Bank 4 JMP@A+DPTR far jump: {mat}")
    require(mat.get("bank1->bank4:far_call", 0) == 1, f"missing Bank 1 -> Bank 4 far call: {mat}")
    for bname in ("bank4", "bank5", "bank6"):
        require(report["banks"][bname]["unresolved_veneer_count"] == 0,
                f"unresolved veneers in {bname}: {report['banks'][bname]}")

    # 3. Verify EC RAM Bank 0..4 extraction & OCTool EC_NEW matching!
    ec_map = report["ec_ram_bank0_4_map"]
    seen_regs = {(r["ec_bank"], r["ec_reg"]): r for r in ec_map["registers"]}
    for expected in (
        (0, "0x40", "ec_vrm_mux_release"),
        (0, "0xdf", "ec_vrm_model_id"),
        (1, "0x80", "ec_vclamp_thermal_7f_89"),
        (1, "0xc1", "ec_rmi_algo_level_c1_c7"),
        (1, "0xc3", "ec_rmi_algo_level_c1_c7"),
        (2, "0x5c", "ec_tr5_mb2_tuner_58_5d"),
        (2, "0x8f", "ec_plc_pinctrl_8f_9d"),
        (2, "0xc0", "ec_amd_oc_board_c0_c4"),
        (4, "0x00", "ec_vrm_arb_mode"),
        (4, "0x02", "ec_vrm_rail_select"),
        (4, "0x17", "ec_vrm_telem_temp_be16"),
        (4, "0x19", "ec_vrm_telem_vout_be16"),
    ):
        b_i, r_hex, oct_name = expected
        require((b_i, r_hex) in seen_regs, f"missing EC[{b_i}, {r_hex}] in extracted map")
        require(
            seen_regs[(b_i, r_hex)]["matched_octool_ec_new"]
            and seen_regs[(b_i, r_hex)]["octool_name"] == oct_name,
            f"EC[{b_i}, {r_hex}] OCTool match failed: {seen_regs[(b_i, r_hex)]}",
        )
    require(len(ec_map["dispatcher_routes_into_focus_banks"]) >= 4,
            f"expected >= 4 EC dispatcher routes into Banks 4/5/6, got {ec_map['dispatcher_routes_into_focus_banks']}")

    # 4. Verify Fan/PWM/Timer, VRM, Thermal, GPIO, SMBus & CLKGEN handler tagging!
    tags = report["sfr_and_domain_handlers"]
    for req_tag in ("fan_pwm_dac", "vrm", "thermal", "gpio_pinctrl", "smbus_i2c_bus", "clkgen_rf_aux"):
        require(req_tag in tags and tags[req_tag]["count"] >= 1,
                f"missing tagged domain {req_tag}: {list(tags.keys())}")
    b6 = report["banks"]["bank6"]
    require("0xc8" in b6["direct_sfr_census"], "missing direct SFR 0xC8 in Bank 6")
    b4 = report["banks"]["bank4"]
    require("0x86" in b4["transitive_sfr_census"] and "0x89" in b4["transitive_sfr_census"],
            f"missing transitive Timer0 SFRs in Bank 4: {b4['transitive_sfr_census']}")

    # 5. Verify strict hardware-bound invariants remain false/null.
    lim = report["hardware_bound_limits"]
    require(
        lim["hardware_accessed"] is False
        and lim["hardware_measured"] is False
        and lim["physical_pin_verified"] is False
        and lim["pwm_or_dac_verified"] is False
        and lim["physical_units_verified"] is False
        and lim["timer_frequency_hz"] is None,
        f"hardware-bound limits violated: {lim}",
    )

    # 6. Verify Ghidra 12.1.4 bundle emit + symbol-aware JSON cross-check + negative mutation guards
    # strictly under workspace scratch_dir (ZERO C: writes!).
    scratch_dir.mkdir(parents=True, exist_ok=True)
    tmp_dir = Path(tempfile.mkdtemp(prefix="wrx90-banks456-selftest-", dir=str(scratch_dir)))
    try:
        # Negative guard 1: strict ZIP verification rejects wrong bytes/hash.
        bad_zip = tmp_dir / "bad.zip"
        bad_zip.write_bytes(b"PK\x05\x06" + b"\x00" * 18)
        try:
            load_verified_input(zip_path=bad_zip, strict=True)
            raise AssertionError("strict ZIP SHA-256 guard failed to reject bad archive")
        except ValueError:
            pass

        bundle_dir = tmp_dir / "bundle"
        gh_out = tmp_dir / "ghidra-out"
        gh_out.mkdir()
        binfo = emit_banks456_ghidra_bundle(analyzer, report, bundle_dir)
        require(len(binfo["views"]) == 3 and set(binfo["views"]) == {"bank4", "bank5", "bank6"},
                f"expected 3 bank views in bundle, got {binfo['views']}")
        require((bundle_dir / "scripts/Wrx90Banks456Study.java").is_file(), "missing Java postScript")
        require((bundle_dir / "run-ghidra-banks456.sh").is_file(), "missing runner script")

        # Synthesize mock Ghidra 12.1.4 JSON outputs (including post-analysis symbolized operand!).
        for bank, sample_pc in ((4, 0x4100), (5, 0x5600), (6, 0x4300)):
            bname = f"bank{bank}"
            view = analyzer.views[bank]
            d = DEEP.decode_mcs51(view, sample_pc)
            # Simulate Ghidra symbolizing operand on bank 6 (e.g. MOV DPTR,#DAT_f5c1) while keeping exact bytes+mnemonic.
            gh_ins = "MOV DPTR,#DAT_f5c1" if bank == 6 else d["text"]
            mock_doc = {
                "schema": "octool.r10.wrx90.ghidra.banks456.v1",
                "ghidra_version": "12.1.4",
                "language": "8051:BE:16:default",
                "bank_view": bname,
                "view_sha256": sha256_hex(view),
                "hardware_execution": False,
                "seed_instructions": [{
                    "pc": hex16(sample_pc),
                    "bytes": d["bytes"],
                    "mnemonic": d["mnemonic"],
                    "instruction": gh_ins,
                }],
                "function_count": 1,
                "functions": [{
                    "entry": hex16(sample_pc),
                    "name": f"FUN_{sample_pc:04x}",
                    "in_paged_bank_window": True,
                    "xrefs_to": ["CODE:222e"],
                    "callees": [],
                    "decompile_ok": True,
                    "pseudocode": "void FUN(void) { return; }\n",
                }],
            }
            (gh_out / f"wrx90-deep-{bname}.json").write_text(
                json.dumps(mock_doc, indent=2) + "\n", encoding="utf-8", newline="\n"
            )

        ing = ingest_banks456_ghidra_studies(analyzer, gh_out)
        require(
            ing["total_checked_instructions"] == 3
            and ing["exact_text_matches"] == 2
            and ing["symbolized_operand_matches"] == 1
            and not ing["mismatches"],
            f"Ghidra ingestion mismatch: {ing}",
        )

        # Negative guard 2: mutate Ghidra mnemonic and verify hard rejection.
        bad_path = gh_out / "wrx90-deep-bank4.json"
        bad_doc = json.loads(bad_path.read_text(encoding="utf-8"))
        bad_doc["seed_instructions"][0]["mnemonic"] = "NOP"
        bad_path.write_text(json.dumps(bad_doc) + "\n", encoding="utf-8", newline="\n")
        try:
            ingest_banks456_ghidra_studies(analyzer, gh_out)
            raise AssertionError("Ghidra mnemonic mismatch guard failed to trigger")
        except ValueError:
            pass
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)

    return {
        "selftest": "PASS",
        "schema": SCHEMA_VERSION,
        "synthetic_banks_verified": 5,
        "focus_banks_verified": [4, 5, 6],
        "keil_sync_verified": {
            "lstkxdata_0x2f4d": ks["lstkxdata_inline4_sites"],
            "ccase_0x2fa8": ks["ccase_tables_decoded"],
            "icase_0x2fce": ks["icase_tables_decoded"],
            "jmptbl_73": ks["jmptbl_73_tables_decoded"],
        },
        "far_veneers_resolved": cg["total_far_veneers"],
        "ec_ram_registers_matched_octool": ec_map["matched_octool_ec_new_count"],
        "domain_tags_verified": sorted(tags.keys()),
        "mutation_guards_passed": 2,
        "zero_c_drive_writes": True,
    }


def _parse_banks_arg(raw):
    banks = tuple(sorted({int(x.strip()) for x in raw.split(",") if x.strip()}))
    for b in banks:
        require(b in DEEP.ACTIVE_BANKS, f"unsupported bank {b}; expected subset of {DEEP.ACTIVE_BANKS}")
    return banks


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    src = parser.add_mutually_exclusive_group(required=True)
    src.add_argument(
        "--selftest",
        action="store_true",
        help="run offline 5-bank synthetic EC firmware selftest (zero external files or C: writes)",
    )
    src.add_argument("--zip", type=Path, help="ASUS Pro WS WRX90E-SAGE SE BIOS 1405 .zip archive")
    src.add_argument("--cap", type=Path, help="ASUS Pro WS WRX90E-SAGE SE BIOS 1405 .CAP capsule")
    src.add_argument("--mbec", type=Path, help="extracted 128 KiB MBEC-X690-0139 binary")
    parser.add_argument(
        "--allow-unpinned",
        action="store_true",
        help="skip pinned 1405 ZIP/CAP/MBEC SHA-256 locks",
    )
    parser.add_argument(
        "--banks",
        default="4,5,6",
        help="comma-separated active banks to analyze in depth (default: 4,5,6)",
    )
    parser.add_argument(
        "--emit-ghidra-bundle",
        type=Path,
        help="emit Ghidra 12.1.4 MCS-51 bank views, seeds JSON, Java postScript & runner",
    )
    parser.add_argument(
        "--ghidra-study",
        type=Path,
        help="ingest and cross-verify wrx90-deep-bank*.json outputs from Ghidra 12.1.4",
    )
    parser.add_argument("--output", type=Path, help="write JSON report to file")
    parser.add_argument(
        "--scratch",
        type=Path,
        default=ROOT / ".tmp-codex" / "tmp" / "r10-fw-wrx90",
        help="workspace-local temp directory for --selftest (never uses C:)",
    )
    args = parser.parse_args()

    if args.selftest:
        res = run_selftest(args.scratch)
        payload = json.dumps(res, indent=2) + "\n"
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(payload, encoding="utf-8", newline="\n")
        else:
            sys.stdout.write(payload)
        return

    focus_banks = _parse_banks_arg(args.banks)
    mbec, meta = load_verified_input(
        cap_path=args.cap,
        zip_path=args.zip,
        mbec_path=args.mbec,
        strict=not args.allow_unpinned,
    )
    analyzer = Banks456Analyzer(mbec, meta, focus_banks=focus_banks)
    report = analyzer.analyze()
    if args.emit_ghidra_bundle:
        report["ghidra_bundle"] = emit_banks456_ghidra_bundle(
            analyzer, report, args.emit_ghidra_bundle
        )
    if args.ghidra_study:
        report["ghidra_cross_check"] = ingest_banks456_ghidra_studies(
            analyzer, args.ghidra_study
        )

    payload = json.dumps(report, indent=2) + "\n"
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(payload, encoding="utf-8", newline="\n")
    else:
        sys.stdout.write(payload)


if __name__ == "__main__":
    main()

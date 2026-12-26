#!/usr/bin/env python3
"""R10 Track 2 reproducible auditor for the 18-study / 235-function Ghidra corpus.

Validates the full Cloud Ghidra 12.1.4 + morluto/rea decompiled corpus
(18 studies, 235 procedure_pseudo_code artifacts) and cross-checks all 19
confirmed semantic discrepancies (5 CRITICAL, 6 HIGH, 6 MEDIUM, 2 LOW) plus
6 intentional security hardening invariants against the C++ codebase.

Supports:
  --corpus <dir>     Run full 18-study / 235-function audit + C++ cross-check
  --selftest         Run CI-safe synthetic self-test (no private artifacts needed)
  --repo-root <dir>  Override repository root for C++ checks
  --json-out <file>  Write machine-readable JSON audit report
  --fail-on-open     Return non-zero if any of the 19 findings remain OPEN

Python 3.8+ compatible. Zero private binary slices embedded.
"""

import argparse
import json
import os
import re
import sys
import tempfile
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Tuple


EXPECTED_STUDIES: Dict[str, int] = {
    "r9_d00_dispatch_bus": 14,
    "r9_d01_board_unported": 14,
    "r9_d02_os_devices": 12,
    "r9_d03_rw_debug": 13,
    "r9_d04_vrm_fan_clamp": 14,
    "r9_d05_board_eng": 14,
    "r9_d06_amd_oc": 14,
    "r9_d07_intel_ctl": 14,
    "r9_d08_intel_xoc_pm": 14,
    "r9_d09_octvb_vf": 14,
    "r9_d10a_ddr5_spd_pmic": 13,
    "r9_d10b_ddr5_ckd_rcd_flex": 14,
    "r9_d11_ui_affinity": 11,
    "r9_d12_db_bt": 13,
    "r9_d13_i3c_suite": 14,
    "r9_delta_amd_rw": 11,
    "r9_delta_amd_ui": 10,
    "r9_delta_main_intel": 12,
}

EXPECTED_STUDY_COUNT = 18
EXPECTED_FUNCTION_COUNT = 235

SEVERITY_ORDER = ("CRITICAL", "HIGH", "MEDIUM", "LOW")


class FindingRule(object):
    """Structured cross-check rule pairing a Ghidra anchor with C++ code state."""

    def __init__(
        self,
        finding_id: str,
        severity: str,
        title: str,
        study: str,
        ghidra_addr: str,
        ghidra_symbol: str,
        ghidra_patterns: Sequence[str],
        cpp_file: str,
        cpp_open_patterns: Sequence[str],
        cpp_fixed_patterns: Sequence[str],
        cpp_scope_start: Optional[str] = None,
        cpp_scope_chars: int = 8000,
        cpp_open_requires_absent: Sequence[str] = (),
    ) -> None:
        self.finding_id = finding_id
        self.severity = severity
        self.title = title
        self.study = study
        self.ghidra_addr = ghidra_addr.lower()
        self.ghidra_symbol = ghidra_symbol
        self.ghidra_patterns = tuple(ghidra_patterns)
        self.cpp_file = cpp_file
        self.cpp_open_patterns = tuple(cpp_open_patterns)
        self.cpp_fixed_patterns = tuple(cpp_fixed_patterns)
        self.cpp_scope_start = cpp_scope_start
        self.cpp_scope_chars = cpp_scope_chars
        self.cpp_open_requires_absent = tuple(cpp_open_requires_absent)


FINDING_RULES: Tuple[FindingRule, ...] = (
    # --- CRITICAL (5) ---
    FindingRule(
        finding_id="F01",
        severity="CRITICAL",
        title="Get_AC_LL integer division truncates loadlines < 1.0 mOhm to 0",
        study="r9_d00_dispatch_bus",
        ghidra_addr="0x910130",
        ghidra_symbol="MainWindow::on_actionGet_AC_LL_triggered",
        ghidra_patterns=(
            r"QString::number\(\(double\)\(",
            r"/\s*dVar18",
        ),
        cpp_file="gui/core/r84_s02b_board_eng.cpp",
        cpp_scope_start="const double scaledSio =",
        cpp_scope_chars=1200,
        cpp_open_patterns=(
            r"res\.dcLl\s*=\s*\(res\.targetVMv\s*-\s*static_cast<int>\(scaledSio\)\)\s*/\s*maxIInt",
            r"res\.acLl\s*=\s*\(res\.targetVMv\s*-\s*res\.minOscMv\)\s*/\s*maxIInt",
        ),
        cpp_fixed_patterns=(
            r"(?:dcLl|dcLlMohm)\s*=\s*(?:\(maxI\s*>\s*0\.0\)\s*\?\s*)?static_cast<double>\(",
        ),
    ),
    FindingRule(
        finding_id="F02",
        severity="CRITICAL",
        title="applyAmdPState overwrites MSR 0xC0010064+i from 0 without RMW, omits Idd, reverses CPB order",
        study="r9_delta_amd_rw",
        ghidra_addr="0x7728c0",
        ghidra_symbol="cpufunctions::on_pushButton_7_clicked",
        ghidra_patterns=(
            r"0xc0010064",
            r"0x40000000",
        ),
        cpp_file="gui/core/r84_s03_amd_oc.cpp",
        cpp_scope_start="CpuFunctionsStatus applyAmdPState(",
        cpp_scope_chars=4000,
        cpp_open_patterns=(
            r"0x[cC]0010064u",
            r"0x[cC]0010015u",
        ),
        cpp_open_requires_absent=(
            r"msrRead\([^;]*(?:0x[cC]0010064u|pstateMsr)",
        ),
        cpp_fixed_patterns=(
            r"msrRead\([^;]*(?:0x[cC]0010064u|pstateMsr)",
        ),
    ),
    FindingRule(
        finding_id="F03",
        severity="CRITICAL",
        title="IntelCtl6::onApplySpecificCores wrong V/F formula (+66.7 mV), missing >=6000 dual-slope, 1450 mV cap",
        study="r9_delta_main_intel",
        ghidra_addr="0x61f120",
        ghidra_symbol="intel_ctl6::on_pushButton_8_clicked",
        ghidra_patterns=(
            r"0\.243361436",
            r"86\.7264035",
            r"0\.482749456",
            r"121\.6181811",
        ),
        cpp_file="gui/core/r84_s04a_intel_ctl.cpp",
        cpp_scope_start="IntelCtl6Controller::onApplySpecificCores(",
        cpp_scope_chars=9500,
        cpp_open_patterns=(
            r"0\.243361436\s*\*\s*df\s*\+\s*static_cast<double>\(row\.fusedVidMv\)\s*-\s*20\.0",
            r"1450\.0",
        ),
        cpp_fixed_patterns=(
            r"86\.7264035",
            r"0\.482749456",
            r"1250(?:\.0)?",
        ),
    ),
    FindingRule(
        finding_id="F04",
        severity="CRITICAL",
        title="IntelCtl6::onApplyFabric missing tile routing, CCD 1 write, ratio byte [7:0] & 0x04/0x12 retry",
        study="r9_d07_intel_ctl",
        ghidra_addr="0x61e4a0",
        ghidra_symbol="intel_ctl6::apply_fabric_clicked",
        ghidra_patterns=(
            r"0x80000210",
            r"0x1000ff",
        ),
        cpp_file="gui/core/r84_s04a_intel_ctl.cpp",
        cpp_scope_start="IntelCtl6Controller::onApplyFabric(",
        cpp_scope_chars=2500,
        cpp_open_patterns=(
            r"mb\.transact\(0u,\s*0x80000210u,\s*0u",
        ),
        cpp_open_requires_absent=(
            r"0x1000ffu",
        ),
        cpp_fixed_patterns=(
            r"0x1000ffu",
        ),
    ),
    FindingRule(
        finding_id="F05",
        severity="CRITICAL",
        title="IntelCtl6BinaryProfile 0x18f2 .pro layout incompatible with native ELF (float@0x00 vs u16*100@0x20, AoS vs SoA)",
        study="r9_d07_intel_ctl",
        ghidra_addr="0x62aa80",
        ghidra_symbol="intel_ctl6::on_pushButton_11_clicked",
        ghidra_patterns=(
            r"\(undefined2\)\(int\)\([^)]*\*\s*100\.0\)",
            r"puVar22\[0x40\]",
        ),
        cpp_file="gui/core/r84_s04a_intel_ctl.cpp",
        cpp_scope_start="serializeIntelCtl6Profile(",
        cpp_scope_chars=3800,
        cpp_open_patterns=(
            r"writeLeFloat\(buf,\s*0x0000u",
            r"writeLeFloat\(buf,\s*0x0004u",
            r"writeLeFloat\(buf,\s*0x0008u",
        ),
        cpp_fixed_patterns=(
            r"writeLe16\(buf,\s*0x0020u",
            r"writeLe16\(buf,\s*0x0022u",
            r"writeLe16\(buf,\s*0x0024u",
        ),
    ),
    # --- HIGH (6) ---
    FindingRule(
        finding_id="F06",
        severity="HIGH",
        title="r8DecodeSviCsv 2-wire synthetic stub vs full 3-wire AMD SVI3 state machine",
        study="r9_d02_os_devices",
        ghidra_addr="0x4f4270",
        ghidra_symbol="svi_decoder::decode",
        ghidra_patterns=(
            r"0x1f5",
            r"Slave Ack",
            r"Ack Timeout",
        ),
        cpp_file="gui/core/r8_unported_panels.cpp",
        cpp_scope_start="R8SerialSviResult r8DecodeSviCsv(",
        cpp_scope_chars=14000,
        cpp_open_patterns=(
            r"pkt\.slaveAck\s*=\s*true;",
        ),
        cpp_open_requires_absent=(
            r"(?:0x1f5|501u?)",
        ),
        cpp_fixed_patterns=(
            r"(?:0x1f5|501u?)",
            r"Ack Timeout",
        ),
    ),
    FindingRule(
        finding_id="F07",
        severity="HIGH",
        title="stepSlipGovernor & evaluateByCoreStep unsafe DVFS ordering (freq before voltage) + non-atomic rule merge",
        study="r9_d06_amd_oc",
        ghidra_addr="0x6f0b90",
        ghidra_symbol="amd_bycore::caliwhileloop",
        ghidra_patterns=(
            r"Wr_ocvid",
            r"per_ccx_freq_fast",
        ),
        cpp_file="gui/core/r84_s03_amd_oc.cpp",
        cpp_scope_start="int stepSlipGovernor(",
        cpp_scope_chars=3600,
        cpp_open_patterns=(
            r"setPerCcxFreq[\s\S]{1,400}setOcVid",
        ),
        cpp_open_requires_absent=(
            r"(?:lastVidMv|setOcVidMv[\s\S]{1,1200}setPerCcxFreq)",
        ),
        cpp_fixed_patterns=(
            r"(?:lastVidMv|setOcVidMv[\s\S]{1,1200}setPerCcxFreq)",
        ),
    ),
    FindingRule(
        finding_id="F08",
        severity="HIGH",
        title="IntelCtl6::onApplyNpu missing 0x26600 (~600 mV) zero-VID floor before OCMB 0x80000811 write",
        study="r9_d07_intel_ctl",
        ghidra_addr="0x62a700",
        ghidra_symbol="intel_ctl6::npu_clicked",
        ghidra_patterns=(
            r"0x26600",
            r"0x8000081",
        ),
        cpp_file="gui/core/r84_s04a_intel_ctl.cpp",
        cpp_scope_start="IntelCtl6Controller::onApplyNpu(",
        cpp_scope_chars=2500,
        cpp_open_patterns=(
            r"0x80000810u",
        ),
        cpp_open_requires_absent=(
            r"0x26600u?",
        ),
        cpp_fixed_patterns=(
            r"0x26600u?",
        ),
    ),
    FindingRule(
        finding_id="F09",
        severity="HIGH",
        title="NvlXoc::applyVoltages uses ccd << 13 instead of physId << 13; stepRingRatio omits CCD 1 write",
        study="r9_d08_intel_xoc_pm",
        ghidra_addr="0x691680",
        ghidra_symbol="nvl_xoc::on_pushButton_7_clicked",
        ghidra_patterns=(
            r"0x1fff",
            r"0x80000210",
        ),
        cpp_file="gui/core/r84_s04b_xoc_pm_tools.cpp",
        cpp_scope_start="NvlXocController::stepRingRatio(",
        cpp_scope_chars=9000,
        cpp_open_patterns=(
            r"const\s+std::uint32_t\s+ccdRoute\s*=\s*ccd\s*<<\s*13;",
        ),
        cpp_fixed_patterns=(
            r"0x1fffu?\)\s*<<\s*13",
        ),
    ),
    FindingRule(
        finding_id="F10",
        severity="HIGH",
        title="R8I3cMasterController::updateBus/getBusChar 7-bit vs 8-bit (<< 1) static address shift mismatch",
        study="r9_d13_i3c_suite",
        ghidra_addr="0x9f4140",
        ghidra_symbol="i3c_bus_characteristics::refresh",
        ghidra_patterns=(
            r">>\s*1",
        ),
        cpp_file="gui/core/r84_s10_i3c.cpp",
        cpp_scope_start="int R8I3cMasterController::updateBus()",
        cpp_scope_chars=3600,
        cpp_open_patterns=(
            r"f\.payload\[2\]\s*=\s*busChar_\.staticAddrStart;",
            r"busChar_\.staticAddrStart\s*=\s*rx\[13\];",
        ),
        cpp_fixed_patterns=(
            r"busChar_\.staticAddrStart\s*&\s*0x7Fu\)\s*<<\s*1u?",
            r"rx\[1[35]\]\s*>>\s*1u?",
        ),
    ),
    FindingRule(
        finding_id="F11",
        severity="HIGH",
        title="readRcdDfeErrors PG2 RW60 8-read auto-increment FIFO (Capstone-verified exact against _ZN5RCDRW10get_errors @ 0x2a5390)",
        study="r9_d10b_ddr5_ckd_rcd_flex",
        ghidra_addr="0x295d10",
        ghidra_symbol="RCDRW::ReadRcd",
        ghidra_patterns=(
            r"ReadRcd",
        ),
        cpp_file="gui/core/r84_s06_ddr5_mem.cpp",
        cpp_scope_start="int readRcdDfeErrors(",
        cpp_scope_chars=1200,
        cpp_open_patterns=(
            r"readRcdDword\(bus,\s*addr,\s*ch,\s*2u,\s*0x60u,\s*dw\)",
        ),
        cpp_open_requires_absent=(
            r"(?:0x2a5390|auto-incrementing DFE error FIFO|0x60u\s*\+)",
        ),
        cpp_fixed_patterns=(
            r"(?:0x2a5390|auto-incrementing DFE error FIFO|0x60u\s*\+)",
        ),
    ),
    # --- MEDIUM (6) ---
    FindingRule(
        finding_id="F12",
        severity="MEDIUM",
        title="R8CryoCoolerController::applySettings sends SetPowerLevel first instead of last + lacks 10x frame resync",
        study="r9_d02_os_devices",
        ghidra_addr="0x857380",
        ghidra_symbol="intel_cryo_cooler::on_pushButton_clicked",
        ghidra_patterns=(
            r"set_power_level",
            r"set_TempSensorMode",
        ),
        cpp_file="gui/core/r8_unported_panels.cpp",
        cpp_scope_start="int R8CryoCoolerController::applySettings(",
        cpp_scope_chars=1800,
        cpp_open_patterns=(
            r"sendCommand\(R8CryoCmd::SetPowerLevel[\s\S]{1,1200}sendCommand\(R8CryoCmd::SetTempSensorMode",
        ),
        cpp_fixed_patterns=(
            r"sendCommand\(R8CryoCmd::SetTempSensorMode[\s\S]{1,1200}sendCommand\(R8CryoCmd::SetPowerLevel",
        ),
    ),
    FindingRule(
        finding_id="F13",
        severity="MEDIUM",
        title="fan_control unconditionally writes manual duty 0x09 and enables 0x36 before threshold 0x37",
        study="r9_d04_vrm_fan_clamp",
        ghidra_addr="0x813140",
        ghidra_symbol="fan_control::apply_values_current_fan",
        ghidra_patterns=(
            r"set_Critical_Duty\(",
            r"set_Critical_Duty_Enable\(",
        ),
        cpp_file="gui/core/r84_s02a_board_vrm.cpp",
        cpp_scope_start="applyFan",
        cpp_scope_chars=4500,
        cpp_open_patterns=(
            r"rmw\(0x36u,\s*0xfeu,\s*cfg\.critDutyEnable[\s\S]{1,160}wr\(0x37u,\s*cfg\.critDuty\)",
        ),
        cpp_fixed_patterns=(
            r"wr\(0x37u,\s*cfg\.critDuty\)[\s\S]{1,220}rmw\(0x36u,\s*0xfeu",
        ),
    ),
    FindingRule(
        finding_id="F14",
        severity="MEDIUM",
        title="ClkStretchDetector::ingest uses non-consecutive monotonic counter vs 20/20 consecutive all-core window",
        study="r9_d06_amd_oc",
        ghidra_addr="0x7589c0",
        ghidra_symbol="clkstretch::update",
        ghidra_patterns=(
            r"Clock Stretching Detected!",
            r"0\.025",
        ),
        cpp_file="gui/core/r84_s03_amd_oc.cpp",
        cpp_scope_start="bool ClkStretchDetector::ingest(",
        cpp_scope_chars=2200,
        cpp_open_patterns=(
            r"deltasGhz_\.push_back",
        ),
        cpp_open_requires_absent=(
            r"(?:coreStreak|consecutiveStretchTicks_)",
        ),
        cpp_fixed_patterns=(
            r"(?:coreStreak|consecutiveStretchTicks_)",
        ),
    ),
    FindingRule(
        finding_id="F15",
        severity="MEDIUM",
        title="IntelCtl5/6 MSR 0x610 TAU maps PL1 [17:23] instead of PL2 [49:55]; IntelCtl5 hardcodes PCI 0:30:0",
        study="r9_d07_intel_ctl",
        ghidra_addr="0x603090",
        ghidra_symbol="intel_ctl5::on_pushButton_4_clicked",
        ghidra_patterns=(
            r"0x610",
            r"0x270",
        ),
        cpp_file="gui/core/r84_s04a_intel_ctl.cpp",
        cpp_scope_start='{2u,',
        cpp_scope_chars=160000,
        cpp_open_patterns=(
            r'\{2u,\s*"TAU",\s*0x610u,\s*17u,\s*23u\}',
            r"bus\.pciRead\(0u,\s*30u,\s*0u",
        ),
        cpp_fixed_patterns=(
            r'\{2u,\s*"TAU",(?:\s*T::Msr,)?\s*0x610u,\s*49u,\s*55u',
        ),
    ),
    FindingRule(
        finding_id="F16",
        severity="MEDIUM",
        title="arl_memtime/nvl_memtime missing Gear-2 halving, RTL/IOL 0x8000121f/111f & split tRDPDEN bitfield mismatch",
        study="r9_d10b_ddr5_ckd_rcd_flex",
        ghidra_addr="0x519320",
        ghidra_symbol="arl_memtime::on_pushButton_clicked",
        ghidra_patterns=(
            r"0x8000121f",
            r"<<\s*0x1b",
        ),
        cpp_file="gui/core/r84_s06_ddr5_mem.cpp",
        cpp_scope_start="void decodeS06ArlMemtime(",
        cpp_scope_chars=1200,
        cpp_open_patterns=(
            r"writeSplitTrdpdenMailbox\(bus,\s*false,\s*0x10u,\s*0x00u,\s*0,\s*0x0Fu,\s*0x11u,\s*0x00u,\s*4,\s*0x0Fu",
        ),
        cpp_fixed_patterns=(
            r"encodeGear2Timing",
            r"0x8000121fu",
        ),
    ),
    FindingRule(
        finding_id="F17",
        severity="MEDIUM",
        title="R84AffinityThread2Model AMD BCLK write omits Wr_Scratch0/Wr_Scratch1 sync in ECLK modes 0 and 1",
        study="r9_d11_ui_affinity",
        ghidra_addr="0x6d1050",
        ghidra_symbol="Affinity_Thread2::run",
        ghidra_patterns=(
            r"Wr_Scratch0",
            r"Wr_Scratch1",
        ),
        cpp_file="gui/core/r84_s07_ui_util.cpp",
        cpp_scope_start="if (ctx.eclkMode == 0) {",
        cpp_scope_chars=1800,
        cpp_open_patterns=(
            r"if \(ctx\.eclkMode == 0\)\s*\{[\s\S]{1,750}return ctx\.amdMmio->setBclk\(bclkMhz\);\s*\}",
        ),
        cpp_open_requires_absent=(
            r"if \(ctx\.eclkMode == 0\)\s*\{[\s\S]{1,950}writeAmdScratch\(0",
        ),
        cpp_fixed_patterns=(
            r"if \(ctx\.eclkMode == 0\)\s*\{[\s\S]{1,950}writeAmdScratch\(0[\s\S]{1,250}writeAmdScratch\(1",
        ),
    ),
    # --- LOW (2) ---
    FindingRule(
        finding_id="F18",
        severity="LOW",
        title="R84MWindow6Model missing 0.9 scale, R84MWindow7Model missing axis padding, tickDynamicVClamp 1-pt vs 3-pt crosshair",
        study="r9_d11_ui_affinity",
        ghidra_addr="0x941c30",
        ghidra_symbol="mwindow6::update_pos",
        ghidra_patterns=(
            r"0\.9",
        ),
        cpp_file="gui/core/r84_s07_ui_util.cpp",
        cpp_scope_start="void R84MWindow6Model::onResize(",
        cpp_scope_chars=800,
        cpp_open_patterns=(
            r"plotW_\s*=\s*viewportW_;",
            r"plotH_\s*=\s*viewportH_;",
        ),
        cpp_fixed_patterns=(
            r"(?:0\.9|kViewportScale)",
        ),
    ),
    FindingRule(
        finding_id="F19",
        severity="LOW",
        title="DDR5_CKD missing structured bit-packing helper for inverted RW00 [7:4] QCK enables & RW40..42 BCD nibbles",
        study="r9_d10b_ddr5_ckd_rcd_flex",
        ghidra_addr="0x521980",
        ghidra_symbol="ui_ddr5_ckd::apply_clicked",
        ghidra_patterns=(
            r"write_ckd",
        ),
        cpp_file="gui/core/r84_s06_ddr5_mem.cpp",
        cpp_scope_start="int writeDdr5CkdRegs(",
        cpp_scope_chars=1400,
        cpp_open_patterns=(
            r"int writeDdr5CkdRegs\(",
        ),
        cpp_open_requires_absent=(
            r"packDdr5CkdConfig",
        ),
        cpp_fixed_patterns=(
            r"packDdr5CkdConfig",
        ),
    ),
)


class HardeningRule(object):
    """Intentional security/safety hardening invariant that must remain intact."""

    def __init__(
        self,
        rule_id: str,
        title: str,
        cpp_files: Sequence[str],
        required_patterns: Sequence[str] = (),
        forbidden_code_patterns: Sequence[str] = (),
    ) -> None:
        self.rule_id = rule_id
        self.title = title
        self.cpp_files = tuple(cpp_files)
        self.required_patterns = tuple(required_patterns)
        self.forbidden_code_patterns = tuple(forbidden_code_patterns)


HARDENING_RULES: Tuple[HardeningRule, ...] = (
    HardeningRule(
        rule_id="H01",
        title="FlashEC live SPI erase/program permanently blocked (-EPERM)",
        cpp_files=("gui/core/r84_s02b_board_eng.cpp",),
        required_patterns=(
            r"Live EC SPI flash access is permanently blocked \(-EPERM\)",
            r"res\.error\s*=\s*-EPERM;",
        ),
    ),
    HardeningRule(
        rule_id="H02",
        title="X870E / Strix Halo PM table keeps same_boot_verified=false & physical_unit_verified=false",
        cpp_files=("gui/core/r84_s03_amd_oc.cpp",),
        required_patterns=(
            r"same_boot_verified\s*=\s*false;",
            r"physical_unit_verified\s*=\s*false;",
        ),
        forbidden_code_patterns=(
            r"same_boot_verified\s*=\s*true;",
            r"physical_unit_verified\s*=\s*true;",
        ),
    ),
    HardeningRule(
        rule_id="H03",
        title="Q01 no-exit(0) invariant across core r8/r84 controllers",
        cpp_files=(
            "gui/core/r8_unported_panels.cpp",
            "gui/core/r84_s02a_board_vrm.cpp",
            "gui/core/r84_s02b_board_eng.cpp",
            "gui/core/r84_s04b_xoc_pm_tools.cpp",
            "gui/core/r84_s08_s09_db_bt.cpp",
        ),
        forbidden_code_patterns=(
            r"\bexit\s*\(\s*0\s*\)\s*;",
        ),
    ),
    HardeningRule(
        rule_id="H04",
        title="Intel SDM MSR 0x19C digital readout uses 7-bit mask (& 0x7fu, not ELF 0xfe bug)",
        cpp_files=("gui/core/r84_s04b_xoc_pm_tools.cpp",),
        required_patterns=(
            r"\(eax\s*>>\s*16\)\s*&\s*0x7fu",
        ),
    ),
    HardeningRule(
        rule_id="H05",
        title="DDR5 EC_PMIC2 0xCF9 reset & SPD WP safety gates enforce -EPERM",
        cpp_files=("gui/core/r84_s06_ddr5_mem.cpp",),
        required_patterns=(
            r"0xCF9",
            r"return\s+-EPERM;",
        ),
    ),
    HardeningRule(
        rule_id="H06",
        title="I3C receive poller uses bounded reconnect backoff instead of busy spin",
        cpp_files=("gui/core/r84_s10_i3c.cpp",),
        required_patterns=(
            r"reconnectBackoffUs_",
            r"delayUs\(reconnectBackoffUs_\)",
        ),
    ),
)


def strip_cpp_comments_and_strings(text: str) -> str:
    """Remove C/C++ comments and double-quoted string literals for safe code regex checks."""
    pattern = re.compile(
        r'//[^\n]*|/\*[\s\S]*?\*/|"(?:\\.|[^"\\])*"',
        re.MULTILINE,
    )
    return pattern.sub(" ", text)


def extract_pseudo_record(json_path: Path) -> Dict[str, Any]:
    """Parse one morluto/rea Ghidra procedure_pseudo_code JSON file."""
    with json_path.open("r", encoding="utf-8") as fh:
        payload = json.load(fh)

    sc = payload.get("structuredContent")
    if not isinstance(sc, dict):
        content = payload.get("content")
        if isinstance(content, list) and content and isinstance(content[0], dict):
            raw_text = content[0].get("text", "")
            if isinstance(raw_text, str) and raw_text.strip().startswith("{"):
                sc = json.loads(raw_text)
    if not isinstance(sc, dict):
        raise ValueError("Missing structuredContent object in %s" % json_path)

    operation = sc.get("operation", "")
    provider = sc.get("provider") or {}
    provider_id = provider.get("id", "") if isinstance(provider, dict) else ""
    provider_ver = provider.get("version", "") if isinstance(provider, dict) else ""

    pseudo = sc.get("normalized_result")
    if not isinstance(pseudo, str) or not pseudo.strip():
        raw_res = sc.get("raw_result")
        if isinstance(raw_res, dict):
            pseudo = raw_res.get("value")

    if not isinstance(pseudo, str) or not pseudo.strip():
        raise ValueError("Empty procedure_pseudo_code in %s" % json_path)

    m_addr = re.search(r"pseudo-(0x[0-9a-fA-F]+)\.json$", json_path.name)
    addr = m_addr.group(1).lower() if m_addr else "unknown"

    symbol = "unknown"
    for line in pseudo.splitlines()[:12]:
        m_sym = re.match(r"^\s*/\*\s*([A-Za-z_~][A-Za-z0-9_:~<> ,\[\]=*&-]+?)\s*\*/\s*$", line)
        if m_sym and not m_sym.group(1).startswith("WARNING:"):
            symbol = m_sym.group(1).strip()
            break

    return {
        "file": str(json_path),
        "addr": addr,
        "symbol": symbol,
        "operation": operation,
        "provider_id": provider_id,
        "provider_version": provider_ver,
        "lines": len(pseudo.splitlines()),
        "bytes": len(pseudo.encode("utf-8")),
        "pseudo": pseudo,
    }


def load_corpus(corpus_dir: Path) -> Tuple[Dict[str, Dict[str, Dict[str, Any]]], List[str]]:
    """Load and schema-validate all 18 studies and 235 functions."""
    errors: List[str] = []
    studies_data: Dict[str, Dict[str, Dict[str, Any]]] = {}

    if not corpus_dir.is_dir():
        return studies_data, ["Corpus directory does not exist: %s" % corpus_dir]

    present_dirs = sorted([p.name for p in corpus_dir.iterdir() if p.is_dir()])
    missing_studies = sorted(set(EXPECTED_STUDIES.keys()) - set(present_dirs))
    extra_studies = sorted(set(present_dirs) - set(EXPECTED_STUDIES.keys()))

    if missing_studies:
        errors.append("Missing expected studies (%d): %s" % (len(missing_studies), ", ".join(missing_studies)))
    if extra_studies:
        errors.append("Unexpected study directories (%d): %s" % (len(extra_studies), ", ".join(extra_studies)))

    total_funcs = 0
    for study, expected_count in sorted(EXPECTED_STUDIES.items()):
        sdir = corpus_dir / study
        if not sdir.is_dir():
            continue
        json_files = sorted(sdir.rglob("pseudo-0x*.json"))
        if len(json_files) != expected_count:
            errors.append(
                "Study %s expected %d pseudo JSON files, found %d"
                % (study, expected_count, len(json_files))
            )
        func_map: Dict[str, Dict[str, Any]] = {}
        for jf in json_files:
            try:
                rec = extract_pseudo_record(jf)
            except Exception as exc:
                errors.append("Failed to parse %s: %s" % (jf, exc))
                continue
            if rec["operation"] != "procedure_pseudo_code":
                errors.append("Unexpected operation %r in %s" % (rec["operation"], jf))
            if rec["provider_id"] and rec["provider_id"] != "ghidra":
                errors.append("Unexpected provider %r in %s" % (rec["provider_id"], jf))
            func_map[rec["addr"]] = rec
            total_funcs += 1
        studies_data[study] = func_map

    if len(studies_data) != EXPECTED_STUDY_COUNT:
        errors.append("Loaded %d studies, expected %d" % (len(studies_data), EXPECTED_STUDY_COUNT))
    if total_funcs != EXPECTED_FUNCTION_COUNT:
        errors.append("Loaded %d functions, expected %d" % (total_funcs, EXPECTED_FUNCTION_COUNT))

    return studies_data, errors


def evaluate_finding(
    rule: FindingRule,
    studies_data: Dict[str, Dict[str, Dict[str, Any]]],
    repo_root: Path,
) -> Dict[str, Any]:
    """Evaluate one finding rule against both Ghidra corpus and C++ source."""
    study_funcs = studies_data.get(rule.study, {})
    rec = study_funcs.get(rule.ghidra_addr)

    ghidra_ok = False
    ghidra_missing: List[str] = []
    if rec is None:
        ghidra_missing.append("missing %s/pseudo-%s.json" % (rule.study, rule.ghidra_addr))
    else:
        pseudo = rec["pseudo"]
        for pat in rule.ghidra_patterns:
            if not re.search(pat, pseudo, re.MULTILINE):
                ghidra_missing.append(pat)
        ghidra_ok = len(ghidra_missing) == 0

    cpp_path = repo_root / Path(rule.cpp_file)
    cpp_status = "MISSING_CPP"
    cpp_detail = ""
    if cpp_path.is_file():
        full_text = cpp_path.read_text(encoding="utf-8", errors="replace")
        scope_text = full_text
        if rule.cpp_scope_start:
            idx = full_text.find(rule.cpp_scope_start)
            if idx != -1:
                scope_text = full_text[idx : idx + rule.cpp_scope_chars]
            else:
                scope_text = ""

        if not scope_text:
            # Scope anchor itself may have been refactored/renamed when fixed
            fixed_all = all(re.search(p, full_text, re.MULTILINE) for p in rule.cpp_fixed_patterns)
            if fixed_all and rule.cpp_fixed_patterns:
                cpp_status = "FIXED"
                cpp_detail = "scope refactored and fixed signatures present"
            else:
                cpp_status = "UNVERIFIED"
                cpp_detail = "scope anchor not found: %s" % rule.cpp_scope_start
        else:
            open_present = all(re.search(p, scope_text, re.MULTILINE) for p in rule.cpp_open_patterns)
            open_absent_ok = all(
                not re.search(p, scope_text, re.MULTILINE) for p in rule.cpp_open_requires_absent
            )
            fixed_present = all(re.search(p, scope_text, re.MULTILINE) for p in rule.cpp_fixed_patterns)

            if open_present and open_absent_ok:
                cpp_status = "OPEN"
                cpp_detail = "discrepancy signature verified in %s" % rule.cpp_file
            elif fixed_present:
                cpp_status = "FIXED"
                cpp_detail = "Wave 2 fix signature verified in %s" % rule.cpp_file
            else:
                cpp_status = "UNVERIFIED"
                cpp_detail = "neither OPEN nor FIXED signature matched in %s" % rule.cpp_file

    return {
        "id": rule.finding_id,
        "severity": rule.severity,
        "title": rule.title,
        "study": rule.study,
        "ghidra_addr": rule.ghidra_addr,
        "ghidra_symbol": rule.ghidra_symbol,
        "ghidra_verified": ghidra_ok,
        "ghidra_missing": ghidra_missing,
        "cpp_file": rule.cpp_file,
        "cpp_status": cpp_status,
        "cpp_detail": cpp_detail,
    }


def evaluate_hardening(rule: HardeningRule, repo_root: Path) -> Dict[str, Any]:
    """Verify an intentional security/safety hardening invariant in C++."""
    failures: List[str] = []
    combined_raw: List[str] = []
    combined_code: List[str] = []

    for rel in rule.cpp_files:
        p = repo_root / Path(rel)
        if not p.is_file():
            failures.append("missing file %s" % rel)
            continue
        raw = p.read_text(encoding="utf-8", errors="replace")
        combined_raw.append(raw)
        combined_code.append(strip_cpp_comments_and_strings(raw))

    raw_blob = "\n".join(combined_raw)
    code_blob = "\n".join(combined_code)

    for pat in rule.required_patterns:
        if not re.search(pat, raw_blob, re.MULTILINE):
            failures.append("missing required guard: %s" % pat)

    for pat in rule.forbidden_code_patterns:
        if re.search(pat, code_blob, re.MULTILINE):
            failures.append("forbidden pattern present in code: %s" % pat)

    return {
        "id": rule.rule_id,
        "title": rule.title,
        "passed": len(failures) == 0,
        "failures": failures,
    }


def run_audit(corpus_dir: Path, repo_root: Path) -> Dict[str, Any]:
    """Execute complete corpus schema validation, 19-finding audit, and 6-guard hardening check."""
    studies_data, corpus_errors = load_corpus(corpus_dir)

    study_summary: Dict[str, Dict[str, int]] = {}
    total_lines = 0
    total_bytes = 0
    total_funcs = 0
    for st, fmap in sorted(studies_data.items()):
        s_lines = sum(r["lines"] for r in fmap.values())
        s_bytes = sum(r["bytes"] for r in fmap.values())
        study_summary[st] = {
            "functions": len(fmap),
            "pseudocode_lines": s_lines,
            "pseudocode_bytes": s_bytes,
        }
        total_funcs += len(fmap)
        total_lines += s_lines
        total_bytes += s_bytes

    findings = [evaluate_finding(rule, studies_data, repo_root) for rule in FINDING_RULES]
    hardening = [evaluate_hardening(rule, repo_root) for rule in HARDENING_RULES]

    severity_counts = {sev: 0 for sev in SEVERITY_ORDER}
    open_by_sev = {sev: 0 for sev in SEVERITY_ORDER}
    fixed_by_sev = {sev: 0 for sev in SEVERITY_ORDER}
    unverified_findings: List[str] = []
    ghidra_anchor_failures: List[str] = []

    for f in findings:
        sev = f["severity"]
        severity_counts[sev] += 1
        if not f["ghidra_verified"]:
            ghidra_anchor_failures.append("%s: %s" % (f["id"], ", ".join(f["ghidra_missing"])))
        if f["cpp_status"] == "OPEN":
            open_by_sev[sev] += 1
        elif f["cpp_status"] == "FIXED":
            fixed_by_sev[sev] += 1
        else:
            unverified_findings.append("%s (%s): %s" % (f["id"], f["cpp_status"], f["cpp_detail"]))

    hardening_failures = [h for h in hardening if not h["passed"]]

    ok = (
        len(corpus_errors) == 0
        and len(ghidra_anchor_failures) == 0
        and len(unverified_findings) == 0
        and len(hardening_failures) == 0
    )

    return {
        "ok": ok,
        "studies_loaded": len(studies_data),
        "functions_loaded": total_funcs,
        "pseudocode_lines": total_lines,
        "pseudocode_bytes": total_bytes,
        "corpus_errors": corpus_errors,
        "ghidra_anchor_failures": ghidra_anchor_failures,
        "unverified_findings": unverified_findings,
        "severity_counts": severity_counts,
        "open_counts": open_by_sev,
        "fixed_counts": fixed_by_sev,
        "open_total": sum(open_by_sev.values()),
        "fixed_total": sum(fixed_by_sev.values()),
        "findings": findings,
        "hardening": hardening,
        "hardening_passed": len(hardening) - len(hardening_failures),
        "hardening_total": len(hardening),
        "studies": study_summary,
    }


def _make_synthetic_pseudo_json(symbol: str, addr: str, body: str) -> Dict[str, Any]:
    """Create a minimal synthetic morluto/rea JSON object for --selftest (zero private data)."""
    pseudo = "/* %s */\nvoid synthetic_fn(void) {\n%s\n}\n" % (symbol, body)
    return {
        "structuredContent": {
            "provider": {"id": "ghidra", "name": "Ghidra", "version": "12.1.4"},
            "operation": "procedure_pseudo_code",
            "parameters": {"procedure": "file-offset:%s" % addr},
            "normalized_result": pseudo,
        }
    }


def _build_synthetic_corpus(base_dir: Path) -> None:
    """Populate a synthetic 18-study / 235-function corpus for CI-safe --selftest."""
    anchor_bodies: Dict[Tuple[str, str], Tuple[str, str]] = {
        ("r9_d00_dispatch_bus", "0x910130"): (
            "MainWindow::on_actionGet_AC_LL_triggered",
            "QString::number((double)(a - b) / dVar18, &s, 0x47);",
        ),
        ("r9_delta_amd_rw", "0x7728c0"): (
            "cpufunctions::on_pushButton_7_clicked",
            "Rdmsr(0xc0010064 + i); eax |= 0x40000000;",
        ),
        ("r9_delta_main_intel", "0x61f120"): (
            "intel_ctl6::on_pushButton_8_clicked",
            "d1 = df * 0.243361436 - 86.7264035; d2 = df * 0.482749456 - 121.6181811;",
        ),
        ("r9_d07_intel_ctl", "0x61e4a0"): (
            "intel_ctl6::apply_fabric_clicked",
            "ocmb(0x80000210); val = (val & 0x1000ff) | ratio;",
        ),
        ("r9_d07_intel_ctl", "0x62aa80"): (
            "intel_ctl6::on_pushButton_11_clicked",
            "local_1918 = (undefined2)(int)(dVar23 * 100.0); puVar22[0x40] = c;",
        ),
        ("r9_d02_os_devices", "0x4f4270"): (
            "svi_decoder::decode",
            "if (idle > 0x1f5) reset(); log(\"Slave Ack\"); log(\"Ack Timeout\");",
        ),
        ("r9_d06_amd_oc", "0x6f0b90"): (
            "amd_bycore::caliwhileloop",
            "Wr_ocvid(v); per_ccx_freq_fast(c, f);",
        ),
        ("r9_d07_intel_ctl", "0x62a700"): (
            "intel_ctl6::npu_clicked",
            "ocmb(0x80000810); if ((v & ~0xff) == 0) v |= 0x26600; ocmb(0x80000811);",
        ),
        ("r9_d08_intel_xoc_pm", "0x691680"): (
            "nvl_xoc::on_pushButton_7_clicked",
            "cmd = 0x80000210 | ((phys & 0x1fff) << 13);",
        ),
        ("r9_d13_i3c_suite", "0x9f4140"): (
            "i3c_bus_characteristics::refresh",
            "start7 = raw_start >> 1; end7 = raw_end >> 1;",
        ),
        ("r9_d10b_ddr5_ckd_rcd_flex", "0x295d10"): (
            "RCDRW::ReadRcd",
            "/* ReadRcd synthetic anchor */",
        ),
        ("r9_d02_os_devices", "0x857380"): (
            "intel_cryo_cooler::on_pushButton_clicked",
            "set_TempSensorMode(m); set_power_level(p);",
        ),
        ("r9_d04_vrm_fan_clamp", "0x813140"): (
            "fan_control::apply_values_current_fan",
            "set_Critical_Duty(d); set_Critical_Duty_Enable(e);",
        ),
        ("r9_d06_amd_oc", "0x7589c0"): (
            "clkstretch::update",
            "if (set > eff + 0.025) alert(\"Clock Stretching Detected!\");",
        ),
        ("r9_d07_intel_ctl", "0x603090"): (
            "intel_ctl5::on_pushButton_4_clicked",
            "Rdmsr(0x610); ReadPci(bdf, 0x270);",
        ),
        ("r9_d10b_ddr5_ckd_rcd_flex", "0x519320"): (
            "arl_memtime::on_pushButton_clicked",
            "ocmb(0x8000121f); reg6 |= (lo << 0x1b);",
        ),
        ("r9_d11_ui_affinity", "0x6d1050"): (
            "Affinity_Thread2::run",
            "Wr_Scratch0(b); Wr_Scratch1(b);",
        ),
        ("r9_d11_ui_affinity", "0x941c30"): (
            "mwindow6::update_pos",
            "w = (vw + 1) * 0.9; h = (vh + 1) * 0.9;",
        ),
        ("r9_d10b_ddr5_ckd_rcd_flex", "0x521980"): (
            "ui_ddr5_ckd::apply_clicked",
            "DDR5_CKD::write_ckd(buf);",
        ),
    }

    for study, count in sorted(EXPECTED_STUDIES.items()):
        sdir = base_dir / study / "rea-amd-pm-study"
        sdir.mkdir(parents=True, exist_ok=True)
        anchors = [
            (addr, sym, body)
            for (st, addr), (sym, body) in sorted(anchor_bodies.items())
            if st == study
        ]
        used_addrs = set()
        for addr, sym, body in anchors:
            used_addrs.add(addr)
            outp = sdir / ("pseudo-%s.json" % addr)
            outp.write_text(
                json.dumps(_make_synthetic_pseudo_json(sym, addr, body)),
                encoding="utf-8",
            )
        idx = 1
        while len(used_addrs) < count:
            addr = "0x%06x" % (0x100000 + idx)
            idx += 1
            if addr in used_addrs:
                continue
            used_addrs.add(addr)
            outp = sdir / ("pseudo-%s.json" % addr)
            outp.write_text(
                json.dumps(_make_synthetic_pseudo_json("synthetic::fn_%d" % idx, addr, "return;")),
                encoding="utf-8",
            )


def _write_synthetic_cpp_tree(repo_root: Path, patched: bool) -> None:
    """Write minimal synthetic C++ fixtures matching OPEN (patched=False) or FIXED (patched=True)."""
    files: Dict[str, str] = {}

    if not patched:
        files["gui/core/r84_s02b_board_eng.cpp"] = (
            "int R84FlashEc::block() {\n"
            '  // "Live EC SPI flash access is permanently blocked (-EPERM)"\n'
            "  res.error = -EPERM;\n"
            "  return -EPERM;\n"
            "}\n"
            "void R84GetAcLlHarness::run() {\n"
            "  const double scaledSio = static_cast<double>(res.minSioRawMv) * 1.11;\n"
            "  res.dcLl = (res.targetVMv - static_cast<int>(scaledSio)) / maxIInt;\n"
            "  res.acLl = (res.targetVMv - res.minOscMv) / maxIInt;\n"
            "}\n"
        )
        files["gui/core/r84_s03_amd_oc.cpp"] = (
            "void pmInit() {\n"
            "  out.same_boot_verified = false;\n"
            "  out.physical_unit_verified = false;\n"
            "}\n"
            "CpuFunctionsStatus applyAmdPState(int idx) {\n"
            "  msrWrite(0, 0xc0010064u + idx, val);\n"
            "  msrWrite(0, 0xc0010015u, cpb);\n"
            "}\n"
            "bool ClkStretchDetector::ingest(const ClkStretchSample &s) {\n"
            "  deltasGhz_.push_back(s.set - s.eff);\n"
            "  return deltasGhz_.size() >= 20;\n"
            "}\n"
            "int stepSlipGovernor(int f, int v) {\n"
            "  smu.setPerCcxFreq(0, f);\n"
            "  smu.setOcVid(v);\n"
            "  return 0;\n"
            "}\n"
        )
        files["gui/core/r84_s04a_intel_ctl.cpp"] = (
            '{2u,  "TAU", 0x610u, 17u, 23u},\n'
            "void serializeIntelCtl6Profile(std::vector<uint8_t> &buf) {\n"
            "  writeLeFloat(buf, 0x0000u, a);\n"
            "  writeLeFloat(buf, 0x0004u, b);\n"
            "  writeLeFloat(buf, 0x0008u, c);\n"
            "}\n"
            "void IntelCtl6Controller::onApplySpecificCores() {\n"
            "  const double vCurve = clampDouble(0.243361436 * df + static_cast<double>(row.fusedVidMv) - 20.0, 700.0, 1450.0);\n"
            "}\n"
            "void IntelCtl6Controller::onApplyFabric() {\n"
            "  auto rd = mb.transact(0u, 0x80000210u, 0u, true, false);\n"
            "}\n"
            "void IntelCtl6Controller::onApplyNpu() {\n"
            "  auto rd = mb.transact(0u, 0x80000810u, 0u, true, false);\n"
            "}\n"
            "void ctl5Pci() { bus.pciRead(0u, 30u, 0u, 0x270u, 4, cur); }\n"
        )
        files["gui/core/r8_unported_panels.cpp"] = (
            "int R8CryoCoolerController::applySettings(const R8CryoSettings &s) {\n"
            "  sendCommand(R8CryoCmd::SetPowerLevel, s.p);\n"
            "  sendCommand(R8CryoCmd::SetTempSensorMode, s.m);\n"
            "  return 0;\n"
            "}\n"
            "R8SerialSviResult r8DecodeSviCsv(const std::string &csv) {\n"
            "  pkt.slaveAck = true;\n"
            "  return res;\n"
            "}\n"
        )
        files["gui/core/r84_s04b_xoc_pm_tools.cpp"] = (
            "int readTemp(uint32_t eax) { return static_cast<int>((eax >> 16) & 0x7fu); }\n"
            "void NvlXocController::stepRingRatio() {\n"
            "  const std::uint32_t ccdRoute = ccd << 13;\n"
            "}\n"
        )
        files["gui/core/r84_s10_i3c.cpp"] = (
            "int R8I3cReceivePoller::poll() { return delayUs(reconnectBackoffUs_); }\n"
            "int R8I3cMasterController::updateBus() {\n"
            "  f.payload[2] = busChar_.staticAddrStart;\n"
            "  busChar_.staticAddrStart = rx[13];\n"
            "  return 0;\n"
            "}\n"
        )
        files["gui/core/r84_s06_ddr5_mem.cpp"] = (
            "int gateCf9() { /* 0xCF9 */ return -EPERM; }\n"
            "int writeDdr5CkdRegs() { return 0; }\n"
            "int readRcdDfeErrors() {\n"
            "  for (int pin = 0; pin < 8; ++pin) readRcdDword(bus, addr, ch, 2u, 0x60u, dw);\n"
            "  return 0;\n"
            "}\n"
            "void decodeS06ArlMemtime() {\n"
            "  writeSplitTrdpdenMailbox(bus, false, 0x10u, 0x00u, 0, 0x0Fu, 0x11u, 0x00u, 4, 0x0Fu);\n"
            "}\n"
        )
        files["gui/core/r84_s02a_board_vrm.cpp"] = (
            "int applyFan() {\n"
            "  if (!wr(0x09u, cfg.manualDuty)) return st;\n"
            "  if (!rmw(0x36u, 0xfeu, cfg.critDutyEnable ? 0x01u : 0x00u)) return st;\n"
            "  if (!wr(0x37u, cfg.critDuty)) return st;\n"
            "  return 0;\n"
            "}\n"
        )
        files["gui/core/r84_s07_ui_util.cpp"] = (
            "int applyBclk() {\n"
            "  if (ctx.eclkMode == 0) {\n"
            "    return ctx.amdMmio->setBclk(bclkMhz);\n"
            "  }\n"
            "}\n"
            "void R84MWindow6Model::onResize(double viewportW, double viewportH) {\n"
            "  plotW_ = viewportW_;\n"
            "  plotH_ = viewportH_;\n"
            "}\n"
        )
        files["gui/core/r84_s08_s09_db_bt.cpp"] = "int cleanDbBt() { return 0; }\n"
    else:
        files["gui/core/r84_s02b_board_eng.cpp"] = (
            "int R84FlashEc::block() {\n"
            '  // "Live EC SPI flash access is permanently blocked (-EPERM)"\n'
            "  res.error = -EPERM;\n"
            "  return -EPERM;\n"
            "}\n"
            "void R84GetAcLlHarness::run() {\n"
            "  const double scaledSio = static_cast<double>(res.minSioRawMv) * 1.11;\n"
            "  res.dcLlMohm = static_cast<double>(res.targetVMv - scaledSio) / maxI;\n"
            "  res.acLlMohm = static_cast<double>(res.targetVMv - res.minOscMv) / maxI;\n"
            "}\n"
        )
        files["gui/core/r84_s03_amd_oc.cpp"] = (
            "void pmInit() {\n"
            "  out.same_boot_verified = false;\n"
            "  out.physical_unit_verified = false;\n"
            "}\n"
            "CpuFunctionsStatus applyAmdPState(int idx) {\n"
            "  msrWrite(0, 0xC0010015u, cpb);\n"
            "  msrRead(0, 0xC0010064u + idx, cur);\n"
            "  msrWrite(0, 0xC0010064u + idx, next);\n"
            "}\n"
            "bool ClkStretchDetector::ingest(const ClkStretchSample &s) {\n"
            "  coreStreak[s.core] = s.stretched ? coreStreak[s.core] + 1 : 0;\n"
            "  return coreStreak[s.core] >= 20;\n"
            "}\n"
            "int stepSlipGovernor(int f, int v) {\n"
            "  if (v > lastVidMv) { smu.setOcVid(v); smu.setPerCcxFreq(0, f); }\n"
            "  return 0;\n"
            "}\n"
        )
        files["gui/core/r84_s04a_intel_ctl.cpp"] = (
            '{2u,  "TAU", 0x610u, 49u, 55u},\n'
            "void serializeIntelCtl6Profile(std::vector<uint8_t> &buf) {\n"
            "  writeLe16(buf, 0x0020u, a);\n"
            "  writeLe16(buf, 0x0022u, b);\n"
            "  writeLe16(buf, 0x0024u, c);\n"
            "}\n"
            "void IntelCtl6Controller::onApplySpecificCores() {\n"
            "  double d1 = df * 0.243361436 - 86.7264035;\n"
            "  double d2 = df * 0.482749456 - 121.6181811;\n"
            "  double v = clampDouble(d1 + row.fusedVidMv, 700.0, 1250.0);\n"
            "}\n"
            "void IntelCtl6Controller::onApplyFabric() {\n"
            "  uint32_t next = (rd.data & 0x1000ffu) | ratio;\n"
            "}\n"
            "void IntelCtl6Controller::onApplyNpu() {\n"
            "  if ((rd.data & 0xffffff00u) == 0u) patched |= 0x26600u;\n"
            "}\n"
        )
        files["gui/core/r8_unported_panels.cpp"] = (
            "int R8CryoCoolerController::applySettings(const R8CryoSettings &s) {\n"
            "  sendCommand(R8CryoCmd::SetTempSensorMode, s.m);\n"
            "  sendCommand(R8CryoCmd::SetPowerLevel, s.p);\n"
            "  return 0;\n"
            "}\n"
            "R8SerialSviResult r8DecodeSviCsv(const std::string &csv) {\n"
            '  if (idle > 0x1f5) status = "Ack Timeout";\n'
            "  return res;\n"
            "}\n"
        )
        files["gui/core/r84_s04b_xoc_pm_tools.cpp"] = (
            "int readTemp(uint32_t eax) { return static_cast<int>((eax >> 16) & 0x7fu); }\n"
            "void NvlXocController::stepRingRatio() {\n"
            "  const std::uint32_t ccdRoute = (physId & 0x1fffu) << 13;\n"
            "}\n"
        )
        files["gui/core/r84_s10_i3c.cpp"] = (
            "int R8I3cReceivePoller::poll() { return delayUs(reconnectBackoffUs_); }\n"
            "int R8I3cMasterController::updateBus() {\n"
            "  f.payload[2] = static_cast<uint8_t>((busChar_.staticAddrStart & 0x7Fu) << 1u);\n"
            "  busChar_.staticAddrStart = static_cast<uint8_t>(rx[13] >> 1u);\n"
            "  return 0;\n"
            "}\n"
        )
        files["gui/core/r84_s06_ddr5_mem.cpp"] = (
            "int gateCf9() { /* 0xCF9 */ return -EPERM; }\n"
            "int writeDdr5CkdRegs() { return packDdr5CkdConfig(); }\n"
            "int readRcdDfeErrors() {\n"
            "  for (int pair = 0; pair < 4; ++pair) readRcdDword(bus, addr, ch, 2u, 0x60u + pair * 4u, dw);\n"
            "  return 0;\n"
            "}\n"
            "void decodeS06ArlMemtime() {\n"
            "  uint32_t g2 = encodeGear2Timing(val);\n"
            "  mb.transact(0u, 0x8000121fu, g2);\n"
            "}\n"
        )
        files["gui/core/r84_s02a_board_vrm.cpp"] = (
            "int applyFan() {\n"
            "  if (cfg.mode == 0 && !wr(0x09u, cfg.manualDuty)) return st;\n"
            "  if (!wr(0x37u, cfg.critDuty)) return st;\n"
            "  if (!rmw(0x36u, 0xfeu, cfg.critDutyEnable ? 0x01u : 0x00u)) return st;\n"
            "  return 0;\n"
            "}\n"
        )
        files["gui/core/r84_s07_ui_util.cpp"] = (
            "int applyBclk() {\n"
            "  if (ctx.eclkMode == 0) {\n"
            "    rc = amdMmio->setBclk(bclkMhz);\n"
            "    ctx.sink->writeAmdScratch(0, bclkMhz);\n"
            "    ctx.sink->writeAmdScratch(1, bclkMhz);\n"
            "    return rc;\n"
            "  }\n"
            "}\n"
            "void R84MWindow6Model::onResize(double viewportW, double viewportH) {\n"
            "  plotW_ = (viewportW + 1.0) * 0.9;\n"
            "  plotH_ = (viewportH + 1.0) * 0.9;\n"
            "}\n"
        )
        files["gui/core/r84_s08_s09_db_bt.cpp"] = "int cleanDbBt() { return 0; }\n"

    for rel, content in files.items():
        p = repo_root / Path(rel)
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content, encoding="utf-8")


def run_selftest() -> int:
    """Run CI-safe synthetic verification including positive & mutation tests."""
    with tempfile.TemporaryDirectory(prefix="r10-t2-selftest-") as td:
        root = Path(td)
        corpus_dir = root / "corpus"
        repo_open = root / "repo_open"
        repo_fixed = root / "repo_fixed"

        _build_synthetic_corpus(corpus_dir)
        _write_synthetic_cpp_tree(repo_open, patched=False)
        _write_synthetic_cpp_tree(repo_fixed, patched=True)

        # Case 1: Intact 18-study / 235-function corpus + OPEN C++ tree
        r_open = run_audit(corpus_dir, repo_open)
        assert r_open["ok"], "Expected selftest open case ok, got: %s" % r_open
        assert r_open["studies_loaded"] == 18
        assert r_open["functions_loaded"] == 235
        assert r_open["open_total"] == 19, "Expected 19 OPEN, got %d" % r_open["open_total"]
        assert r_open["fixed_total"] == 0
        assert r_open["severity_counts"] == {"CRITICAL": 5, "HIGH": 6, "MEDIUM": 6, "LOW": 2}
        assert r_open["hardening_passed"] == 6

        # Case 2: Mutation verification — patched C++ tree flips all 19 findings to FIXED
        r_fixed = run_audit(corpus_dir, repo_fixed)
        assert r_fixed["ok"], "Expected selftest fixed case ok, got: %s" % r_fixed
        assert r_fixed["open_total"] == 0, "Expected 0 OPEN, got %d" % r_fixed["open_total"]
        assert r_fixed["fixed_total"] == 19, "Expected 19 FIXED, got %d" % r_fixed["fixed_total"]

        # Case 3: Mutation verification — corrupt pseudocode must fail schema check
        target_json = corpus_dir / "r9_d00_dispatch_bus" / "rea-amd-pm-study" / "pseudo-0x910130.json"
        orig_json = target_json.read_text(encoding="utf-8")
        target_json.write_text(
            json.dumps({"structuredContent": {"operation": "procedure_pseudo_code", "normalized_result": ""}}),
            encoding="utf-8",
        )
        r_bad_pseudo = run_audit(corpus_dir, repo_open)
        assert not r_bad_pseudo["ok"] and r_bad_pseudo["corpus_errors"], "Expected empty pseudocode failure"
        target_json.write_text(orig_json, encoding="utf-8")

        # Case 4: Mutation verification — missing study must fail schema check
        study_dir = corpus_dir / "r9_delta_main_intel"
        renamed_dir = corpus_dir / "r9_delta_main_intel_hidden"
        study_dir.rename(renamed_dir)
        r_missing_study = run_audit(corpus_dir, repo_open)
        assert not r_missing_study["ok"] and r_missing_study["corpus_errors"], "Expected missing study failure"
        renamed_dir.rename(study_dir)

        # Case 5: Mutation verification — hardening regression (Q01 exit(0)) must fail
        db_file = repo_open / "gui" / "core" / "r84_s08_s09_db_bt.cpp"
        db_file.write_text("void bad() { exit(0); }\n", encoding="utf-8")
        r_bad_hardening = run_audit(corpus_dir, repo_open)
        assert not r_bad_hardening["ok"] and r_bad_hardening["hardening_passed"] == 5, (
            "Expected Q01 hardening regression to fail"
        )

    print("[SELFTEST PASS] 18 studies / 235 functions schema, 19 findings (OPEN->FIXED mutation), "
          "corrupt-corpus detection, missing-study detection, and 6 hardening guards verified.")
    return 0


def print_summary(report: Dict[str, Any]) -> None:
    """Print concise human-readable audit summary."""
    sev = report["severity_counts"]
    op = report["open_counts"]
    fx = report["fixed_counts"]
    print(
        "R10-T2 Ghidra 235-Function Audit: studies=%d/%d functions=%d/%d lines=%d bytes=%d"
        % (
            report["studies_loaded"],
            EXPECTED_STUDY_COUNT,
            report["functions_loaded"],
            EXPECTED_FUNCTION_COUNT,
            report["pseudocode_lines"],
            report["pseudocode_bytes"],
        )
    )
    print(
        "Findings: total=%d (CRITICAL=%d, HIGH=%d, MEDIUM=%d, LOW=%d) | OPEN=%d FIXED=%d"
        % (
            sum(sev.values()),
            sev["CRITICAL"],
            sev["HIGH"],
            sev["MEDIUM"],
            sev["LOW"],
            report["open_total"],
            report["fixed_total"],
        )
    )
    print(
        "  OPEN breakdown:  CRITICAL=%d HIGH=%d MEDIUM=%d LOW=%d"
        % (op["CRITICAL"], op["HIGH"], op["MEDIUM"], op["LOW"])
    )
    print(
        "  FIXED breakdown: CRITICAL=%d HIGH=%d MEDIUM=%d LOW=%d"
        % (fx["CRITICAL"], fx["HIGH"], fx["MEDIUM"], fx["LOW"])
    )
    print(
        "Security Hardening Invariants: %d/%d PASS"
        % (report["hardening_passed"], report["hardening_total"])
    )

    for f in report["findings"]:
        print(
            "  [%s] %-8s ghidra=%-4s cpp=%-10s %s (%s @ %s)"
            % (
                f["id"],
                f["severity"],
                "OK" if f["ghidra_verified"] else "MISS",
                f["cpp_status"],
                f["title"],
                f["study"],
                f["ghidra_addr"],
            )
        )

    if report["corpus_errors"]:
        print("CORPUS ERRORS:")
        for e in report["corpus_errors"]:
            print("  - %s" % e)
    if report["ghidra_anchor_failures"]:
        print("GHIDRA ANCHOR FAILURES:")
        for e in report["ghidra_anchor_failures"]:
            print("  - %s" % e)
    if report["unverified_findings"]:
        print("UNVERIFIED FINDINGS:")
        for e in report["unverified_findings"]:
            print("  - %s" % e)
    for h in report["hardening"]:
        if not h["passed"]:
            print("HARDENING FAILURE [%s]: %s" % (h["id"], "; ".join(h["failures"])))


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        description="Audit 18-study / 235-function Cloud Ghidra 12.1.4 corpus against C++ sources."
    )
    parser.add_argument(
        "--corpus",
        type=str,
        default=None,
        help="Path to native-r8-75c193b7-all18 corpus directory",
    )
    parser.add_argument(
        "--repo-root",
        type=str,
        default=None,
        help="Repository root path (default: auto-detected from script location)",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="Run CI-safe synthetic self-test (no private binary corpus required)",
    )
    parser.add_argument(
        "--json-out",
        type=str,
        default=None,
        help="Optional path to write full JSON audit report",
    )
    parser.add_argument(
        "--fail-on-open",
        action="store_true",
        help="Exit non-zero if any of the 19 findings remain OPEN",
    )
    args = parser.parse_args(argv)

    if args.selftest:
        rc = run_selftest()
        if rc != 0 or not args.corpus:
            return rc

    if not args.corpus:
        parser.error("Provide --selftest and/or --corpus <path>.")

    repo_root = (
        Path(args.repo_root).resolve()
        if args.repo_root
        else Path(__file__).resolve().parents[2]
    )
    corpus_dir = Path(args.corpus)
    if not corpus_dir.is_absolute():
        corpus_dir = (Path.cwd() / corpus_dir).resolve()

    report = run_audit(corpus_dir, repo_root)
    print_summary(report)

    if args.json_out:
        out_path = Path(args.json_out)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(
            json.dumps(report, indent=2, sort_keys=False) + "\n",
            encoding="utf-8",
        )

    if not report["ok"]:
        return 1
    if args.fail_on_open and report["open_total"] > 0:
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())

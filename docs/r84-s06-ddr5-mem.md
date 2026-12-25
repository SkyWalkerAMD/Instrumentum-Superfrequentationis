# R8.4-S06: Memory & DDR5 Subsystem Core (`r84_s06_ddr5_mem`)

## 1. Scope & File Ownership

Slice `R8.4-S06` provides a strict C++11, zero-Qt, zero-OS portable core and deterministic mock-backend test suite for all **27 Qt5 classes** (`16` `QWidget` panels + `11` `QThread` workers) and underlying hardware backends in the Memory / DDR5 subsystem of the Linux R8 `octool` binary:

- **Core Header:** [`gui/core/r84_s06_ddr5_mem.h`](../gui/core/r84_s06_ddr5_mem.h)
- **Core Implementation:** [`gui/core/r84_s06_ddr5_mem.cpp`](../gui/core/r84_s06_ddr5_mem.cpp)
- **Unit & Mutation Test Suite:** [`gui/tests/r84_s06_core_test.cpp`](../gui/tests/r84_s06_core_test.cpp)
- **Shared Contracts Used:** [`gui/core/board_panel_registry.h`](../gui/core/board_panel_registry.h), [`gui/core/r8_hw_transport.h`](../gui/core/r8_hw_transport.h), [`gui/core/spd.h`](../gui/core/spd.h), [`gui/core/bounded_json.h`](../gui/core/bounded_json.h)

All entrypoints support explicit execution policy selection:

- `S06ExecutionPolicy::SafeHardwareWrite` **(Product Default):** fail-closed confirmation gates, bounded hardware polls, strict lower/upper voltage clamps, clean register RMW isolation, and fixes for all 18 cataloged hazards (`H01`–`H18`).
- `S06ExecutionPolicy::FaithfulElfReplay` **(Offline Audit / Mock Differential Replay ONLY):** deterministically witnesses documented original ELF quirks without touching live host hardware or hanging in infinite loops.

---

## 2. Complete 27-Class Coverage Inventory (`r84S06ClassInventory()`)

| # | Class | Qt Base | `sizeof` | Window Title | MainWindow Action | Core Model / Backend |
|---:|---|---|---:|---|---|---|
| 1 | `ddr5_spd` | `QWidget` | `0x828` | `"DDR5 SPD"` | `actionDDR5_SPD` | `Ddr5SpdSession`, `DDR5_SPD_Bin`, `IntelPchSpd5118Transport`, `AmdSpd5118Transport` |
| 2 | `pmic` | `QWidget` | `0x378` | `"DDR5 PMIC"` | `actionDDR5_PMIC` | `readPmicSettings`/`Telemetry`/`writePmicSettings`, `applyEcPmic2`, `executePmicMaxoutAllLimits` |
| 3 | `PMIC_Working_Thread` | `QThread` | `0x10` | — | `actionDDR5_PMIC` | `AmdPmicDualBankController::runTelemetryWorkerPass` |
| 4 | `PMIC_Working_Thread2` | `QThread` | `0x10` | — | `actionDDR5_PMIC` | `AmdPmicDualBankController::runSettingsWorkerPass` |
| 5 | `pmic_amd` | `QWidget` | `0x430` | `"DDR5 PMIC"` / `"ABCD"` / `"EFGH"` | `actionDDR5_PMIC_2` | `AmdPmicDualBankController`, `applyRenesasHackReadMv` / `encodeRenesasHackWriteMv` |
| 6 | `AMD_PMIC_Working_Thread` | `QThread` | `0x18` | — | `actionDDR5_PMIC_2` | `AmdPmicDualBankController::runTelemetryWorkerPass` |
| 7 | `AMD_PMIC_Working_Thread2` | `QThread` | `0x18` | — | `actionDDR5_PMIC_2` | `AmdPmicDualBankController::runSettingsWorkerPass` |
| 8 | `pmic_raw` | `QWidget` | `0x3f8` | `"Raw PMIC Values"` | `actionDDR5_PMIC` | `PmicRawController` |
| 9 | `ui_ddr5_ckd` | `QWidget` | `0x68` | `"DDR5 CKD"` | `actionDDR5_CKD` | `discoverDdr5CkdAddresses`, `readDdr5CkdRegs`, `writeDdr5CkdRegs` |
| 10 | `ui_ddr5_rcd` | `QWidget` | `0xed8` | `"DDR5 RCD"` | `actionDDR5_CKD` | `RcdPanelCoordinator`, `readRcdFullSnapshot`, `writeRcdFullSnapshot`, `executeRcdCommand` |
| 11 | `ui_ddr5_rcd_Working_Thread` | `QThread` | `0x170` | — | `actionDDR5_CKD` | `RcdPanelCoordinator::runWorkingThreadRead` |
| 12 | `ui_ddr5_rcd_Writing_Thread` | `QThread` | `0x170` | — | `actionDDR5_CKD` | `RcdPanelCoordinator::runWritingThreadWrite` |
| 13 | `ui_ddr5_rcd_dumper_Thread` | `QThread` | `0x2f0` | — | `actionDDR5_CKD` | `RcdPanelCoordinator::runDumperThread`, `formatRcdDumpText` |
| 14 | `ui_ddr5_rcd_error` | `QWidget` | `0xb0` | `"Monitor Errors"` | `actionDDR5_CKD` | `RcdPanelCoordinator` (`errorWindowOpen_`, `closeAllBounded`) |
| 15 | `ui_ddr5_rcd_error_Thread` | `QThread` | `0x68` | — | `actionDDR5_CKD` | `RcdPanelCoordinator::runErrorThreadPoll`, `readRcdDfeErrors` |
| 16 | `dimm_flex` | `QWidget` | `0x190` | `"DIMM Flex"` | `actionDIMM_Flex` | `readDimmFlexStatus` (`AdlFlex1`), `encode`/`decodeDimmFlexProfileCsv` |
| 17 | `dimm_flex_Reader_Thread` | `QThread` | `0x98` | — | `actionDIMM_Flex` | `DimmFlexWorkerCoordinator` (`AdlFlex1`) |
| 18 | `dimm_flex2` | `QWidget` | `0x510` | `"DIMM Flex"` | `actionDIMM_Flex` | `readDimmFlexStatus` (`ArlFlex2`, STRIX `0x05` vs `0x02`) |
| 19 | `dimm_flex2_Reader_Thread` | `QThread` | `0x2d8` | — | `actionDIMM_Flex` | `DimmFlexWorkerCoordinator` (`ArlFlex2`) |
| 20 | `dimm_flex3` | `QWidget` | `0x688` | `"DIMM Flex"` | `actionDIMM_Flex` | `readDimmFlexStatus` (`NvlFlex3`, `0x0D`) + R8 SAGV timing path |
| 21 | `dimm_flex3_Reader_Thread` | `QThread` | `0x2a0` | — | `actionDIMM_Flex` | `DimmFlexWorkerCoordinator` (`NvlFlex3`) |
| 22 | `arl_memtime` | `QWidget` | `0x3a0` | `"ARL Mem Timings"` | `actionMemory_Timings` | `writeTimingMailbox`, `writeSplitTrdpdenMailbox`, `decodeOdtMatrixEnabled(..., false)` |
| 23 | `gnr_memtime` | `QWidget` | `0x60` | `"GNR SP Mem Timings"` | `actionMemory_Timings` | `computeGnrActualTiming`, `readGnrChannelTrainingRegs` |
| 24 | `nvl_memtime` | `QWidget` | `0x160` | `"NVL Mem Timings"` | `actionMemory_Timings` | `readDynamicFreqSagv`, `writeDynamicFreqSagv`, `readNvlTimingMailbox`, `formatNvlTimingValue`, `decodeOdtMatrixEnabled(..., true)` |
| 25 | `dram_tuners` | `QWidget` | `0x50` | `"Intel DRAM Tuners"` | `actionCommon_DRAM_Tuners` | `normalizeDramTunerPath`, `parseMrcRegDefines` |
| 26 | `gnr_dram_tuners` | `QWidget` | `0x78` | `"GNR SP DRAM Tuners"` | `actionCommon_DRAM_Tuners` | `gnrDramTunerTabNames` (6 tabs), `gnrSpR8TunerStringDeltas` (4 strings) |
| 27 | `nvl_dram_tuners` | `QWidget` | `0x60` | `"NVL DRAM Tuners"` | `actionCommon_DRAM_Tuners` | `nvlDramTunerTabNames` (4 tabs) |

---

## 3. Six Semantic R8 Deltas Implemented

1. **`GET_DYNAMIC_FREQ` (`readDynamicFreqSagv`) & `SET_DYNAMIC_FREQ` (`writeDynamicFreqSagv`):** Resolves 32-bit/64-bit MCHBAR (`PCI 0:0:0 + 0x48` and `+0x4C` on NVL), writes `0x80000022` / `0x80000122` to `MCHBAR + 0x5DA4`, bounds bit-31 busy polling to `200` iterations (`-ETIMEDOUT`), and reads/writes SAGV point at `MCHBAR + 0x5DA0`. Always composes `mchbar + offset` via `r8MmioWrite` in Safe mode (defeating `H01`).
2. **`NVL_MEMTWEAKIT_Timings::getval_frommem2` (`readNvlTimingMailbox`):** Reads current SAGV point via `GET_DYNAMIC_FREQ`; if `(target >> 5) == cur`, switches temporarily to `(cur == 3 ? 1 : cur + 1)` via `SET_DYNAMIC_FREQ`, issues MSR `0x150` OC Mailbox read (`0x8000001E`), polls bit 63 up to `100` iterations, performs one extra `msrRead(0x150)`, and unconditionally restores `SET_DYNAMIC_FREQ(cur)` even on MSR timeout.
3. **`nvl_memtime::refresh()` (`formatNvlTimingValue`):** Formats UI timing index `5` (`CR` — Command Rate) as `"1"` when `raw == 0` and `"2"` when `raw != 0`. ODT Matrix reads `MCHBAR + 0xE088` bit 8 (`0x100`) on NVL vs bit 24 (`0x01000000`) on ARL.
4. **`nvl_memtime::on_pushButton_clicked()` (`writeTimingMailbox`):** Silently skips UI index `0x3D` (`61` = `tRPPB`) on NVL with zero MSR `0x150` writes (`skippedOut = true`), while writing normally on ARL.
5. **`MB_SMB::SMB_WR_I2C_WRITE` (`mbSmbWriteI2cBlock255`):** Enforces `1..255` byte payload length (`-EINVAL` on empty or `> 255B`), documenting cross-slice provenance (`vrm2308::wr32`).
6. **`GNR_SP_MEM_CFG` 4 Updated Tuner Strings (`gnrSpR8TunerStringDeltas`):**
   - `PDM_CURRENT_STATE_RANK2` -> `PDM_CURRENT_STATE_RANK3` (3 occurrences)
   - `CTLE Constant-gm stage gain control (RXBIAS_RXGAIN_CTL)` -> `Rxbias RX Xtalk gain enable (RXBIAS_RX_XTALK_GMCTRL)`
   - `Tx DQ Delay Adjust (TXDQ_DLY_ADJ)` -> `LDO per nibble delay conrol (LDO_DLY_CTRL)`
   - `DFE pbias trim (DFE_PBIAS_TRIM)` -> `DFE nbias VOC trim (DFE_NBIAS_VOC_TRIM)`

---

## 4. Safety & Hazard Mitigation Matrix (`H01`–`H18`)

| ID | Subsystem | Original ELF Hazard / Quirk | `SafeHardwareWrite` Mitigation (Default) |
|---|---|---|---|
| **H01** | NVL MemTime | `RW_MMIO::Wr_MMIO` drops `base_addr`, writing physical `0x5DA0/5DA4` | Always uses overflow-checked `r8MmioWrite(bus, mchbar, ...)` and rejects `mchbar == 0` |
| **H02** | DDR5 SPD | `"Enable SPD WR in BIOS!"` warning falls through into EEPROM write | Hard-aborts with `-EACCES` and 0 MR12/MR13/EEPROM writes; also enforces `confirmWrite` (`-EPERM`) |
| **H03** | DDR5 SPD | Blasts 62 Hub/MR regs (`MR0..MR63` excl. `0x0C/0x0D`) & 0 us `tWR` | Refuses non-control MR writes; enforces `tWR = 5000 us` via `R8Clock` + byte readback verification |
| **H04** | DDR5 SPD | Unconditional EXPO CRC clobbers XMP User 1 CRC (`0x3BE..0x3BF`); stale Save Base/XMP CRCs | Always updates Base CRC on Save & Write; EXPO CRC only on `"EXPO"`; updates XMP 3.0 CRCs cleanly |
| **H05** | DDR5 SPD | `is_spdwr_en` returns `false` unconditionally if `MR11 != 0` | Saves original `MR11`, toggles `0 <-> 1`, restores original `MR11`, returns true write-enable state |
| **H06** | DDR5 PMIC | `sum_current` reads `R1A`, writes modified byte to `R1B` | RMWs `R1B` only; never reads `R1A` or cross-writes registers |
| **H07** | Intel PMIC | `pushButton_5` emits immediate `outb(0xCF9, 0x0E)` hard platform reset | Fail-closed `-EPERM` unless BOTH `allowHardReset && hardResetConfirmed` are explicitly set; Replay mode never fires live I/O |
| **H08** | `EC_PMIC2` | Missing lower clamp (`< 800 mV` SWA/SWB, `< 1500 mV` SWC) wraps to near-max lethal voltage | Validates `slot < 8`, strict `[800, 1435/2070]` / `[1500, 2135]` mV & finite `[0, 7.875]` A up-front (`-ERANGE`, 0 EC writes); RMWs `EC[1, 0x78]` preserving bits `[1:0]` |
| **H09** | DDR5 PMIC | 10-register `maxout_all_limits` disables OCP/OVP/UVP/thermal limits | Requires `maxoutConfirmed == true` (`-EPERM`, 0 SMBus writes otherwise) and checks every bus return code |
| **H10** | PMIC Route | `actionDDR5_PMIC` probes Storm/Shimada `bus=2` twice, skipping `bus=1` | Probes `bus=2` (`ABCD`) and `bus=1` (`EFGH`) independently on both `actionDDR5_PMIC` and `actionDDR5_PMIC_2` |
| **H11** | `pmic_amd` | Window 2 reads `temperature_main`; `closeEvent` stops both windows | Per-window isolated state; closing Window 0 leaves Window 1 telemetry active |
| **H12** | `pmic_raw` | `Rd_vrmvalues` clears non-empty list and returns early | Atomic single-pass clear + repopulate |
| **H13** | DDR5 CKD | `actionDDR5_CKD` omits `WA_QuitOnClose(false)` & `WA_DeleteOnClose(true)` | Sets both lifecycle attributes cleanly |
| **H14** | DDR5 RCD | `WriteRcd` with empty vector sends `0x0C` instead of `0x4C` Stop | Rejects `data == nullptr || len != 4` with `-EINVAL` before any SMBus write; `writeRcdFullSnapshot` forces `RW04 = 0x00` |
| **H15** | DIMM Flex | Unbounded 100% CPU spin-wait on `dimmflex*_free` & cross-thread `QComboBox` access | Atomic UI-thread combo snapshot + bounded shutdown wait returning `-ETIMEDOUT` |
| **H16** | ARL MemTime | Omits post-write MSR `0x150` busy poll after `0x8000001F` | Bounded bit-63 busy poll after every read/write (`-ETIMEDOUT`) |
| **H17** | DRAM Tuners | Hardcoded Windows backslash paths `mrcreg\adl\reg*.txt` | Normalizes `\` -> `/` and rejects absolute paths and `..` traversal (`-EINVAL`) |
| **H18** | DDR5 SPD | `Get_XMP_Profilename` maps `';' -> 'j'` and ``'`' -> '\''`` | Clean 1:1 printable ASCII decoding in `SafeHardwareWrite` |

---

## 5. Modular Registry (`r84S06Actions()`, 12 Actions)

`PanelActionTable octool::core::r84S06Actions()` exposes 12 offline capture decoders matching `gui/core/board_panel.cpp::findR8PanelAction`:

| # | `board` | `name` | `editable` |
|---:|---|---|---:|
| 1 | `"global"` | `"s06-route-dispatch"` | `false` |
| 2 | `"global"` | `"s06-ddr5-spd-decode"` | `false` |
| 3 | `"global"` | `"s06-ddr5-spd-write-plan"` | `true` |
| 4 | `"global"` | `"s06-pmic-telemetry"` | `false` |
| 5 | `"global"` | `"s06-pmic-apply"` | `true` |
| 6 | `"global"` | `"s06-ddr5-ckd"` | `true` |
| 7 | `"global"` | `"s06-ddr5-rcd"` | `true` |
| 8 | `"global"` | `"s06-dimm-flex"` | `true` |
| 9 | `"nvl"` | `"s06-nvl-memtime"` | `true` |
| 10 | `"arl"` | `"s06-arl-memtime"` | `true` |
| 11 | `"global"` | `"s06-gnr-memtime"` | `false` |
| 12 | `"global"` | `"s06-dram-tuners"` | `false` |

---

## 6. Verification & Mutation-Test Status

- **Local Windows Dual-Compiler Verification (`gui/tests/r84_s06_core_test.cpp`):**
  - **MSVC 19.44** (`/W4 /WX /MT /FI test_assertions.h`, run via `run_no_popup.py`): 0 warnings, 0 errors, all 8 scenario groups (including 14 differential mutation-verification checks covering `H01`–`H18`) pass.
  - **Clang 23.1.7** (`-std=c++11 -O2 -Wall -Wextra -Werror -UNDEBUG -static`, verified static linkage + run via `run_no_popup.py`): 0 warnings, 0 errors, identical pass count.
- **Not run locally (pending Wave Integration / Linux VM / CI):** full CMake/qmake repo integration (`r8_core_sources.cmake`, `r8_core_tests.cmake`, `board_panel.cpp`), Linux GCC ASan+UBSan, and live Linux hardware testing ("未运行，等 CI").

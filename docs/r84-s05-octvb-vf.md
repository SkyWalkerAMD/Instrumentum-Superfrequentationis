# R8.4-S05: Intel OCTVB, V/F Points & V/F Curve Portable C++11 Core

This document records the durable architecture, hardware register protocols, R8 Linux ELF deltas, safety mitigations, and modular panel registry for Slice **R8.4-S05**, implemented strictly in portable C++11 (`-std=c++11`, zero Qt/OS headers) under:

- Header: [r84_s05_octvb_vf.h](../gui/core/r84_s05_octvb_vf.h)
- Implementation: [r84_s05_octvb_vf.cpp](../gui/core/r84_s05_octvb_vf.cpp)
- Unit & Mutation Tests: [r84_s05_core_test.cpp](../gui/tests/r84_s05_core_test.cpp)

---

## 1. Covered Classes (15 Qt5 + 2 Hardware Classes)

| Suite | Classes | Portable C++11 Core Surface |
|---|---|---|
| **OCTVB** | `octvb`, `octvb3`, `octvb4`, `octvb5`, `OCTVB_ARL`, `OCTVB_NVL` | `s05EvaluateOctvbLaunch`, `s05ReadOctvb`, `s05WriteOctvb`, `s05WriteOctvbArlGlobal2`, `s05ComputeOctvbBoost`, `s05AuditOctvbScrollSafety` |
| **V/F Points** | `vfpoints`, `vfpoints_ring`, `vf_points_arl`, `vf_points_nvl`, `target_diesense`, `proposed_vfpt` | `s05ElfInvertBits`, `s05DecodeVfOffsetMv`, `s05EncodeVfOffsetLo32`, `s05ReadOcGate`, `s05EvaluateVfPointsLaunch`, `s05PopulateVfPointsNvlGuard`, `s05ReadVfPoints`, `s05WriteVfPointOffset`, `s05WriteVfPointOffsetRingLegacy`, `s05ReadVfUpdateTelemetry`, `s05LookupLlcLoadlineMohm`, `s05ComputeDieSenseProposal`, `s05FormatProposedVfTable` |
| **V/F Curve & Trace** | `intel_vf_curve`, `intel_vf_curve_helper`, `intel_vf_curve_Working_Thread`, `intel_vf_curve_Working_Thread2`, `intel_vf_Trace_Thread` | `s05EvaluateVfCurveLaunch`, `s05SortVfCurveSamples`, `s05AlignFreq`, `s05RunVfCurveSweep`, `s05PollVfTraceSample`, `S05VfTraceSession` |
| **Shared Transport & Registry** | `MSR 0x150` OC Mailbox, PCode `0x607`/`0x608`, `MSR 0x196`, NVL Turbo Limits (`0x2a`/`0x2b`) | `s05OcmbTransfer`, `s05PcodeMailboxRead`, `s05ReadOctvbSupport`, `s05SetTvbClip`, `s05SetRingDownbinDisable`, `s05SetVoltOptDisable`, `s05SetPerCoreOverride`, `s05ReadIntelBclkOcmb`, `s05ReadIntelSocBclk`, `s05ReadAcDcLoadlineMohm`, `s05DecodeMsr196PllVoltage`, `s05ReadCorePllRatioVoltage`, `s05GetNvlOcTurboRatioLimits`, `s05SetNvlOcTurboRatioLimits`, `r84S05Actions` |

All hardware access runs exclusively through `octool::core::R8LowLevelBus` and `octool::core::R8Clock` (`gui/core/r8_hw_transport.h`), allowing deterministic zero-sleep mock execution in unit tests while preserving exact bus/timing semantics on live Linux sessions (`R8SessionBus`).

---

## 2. R8 Linux ELF Semantic Deltas (OLD `44598dc8` -> NEW `75c193b7`)

All 403 S05 functions were diffed across pre-R8 and R8 Linux ELFs. Exactly **3 semantic deltas** exist in R8:

1. **`MainWindow::on_actionOCTVB_triggered` (`0x90c920`):** Hoists `GLOBAL_IS_NVL` check **before** `octvb_support()`. On Nova Lake, unconditionally constructs `octvb5` without probing `MSR 0x150` `0x80000124` or displaying `"OCTVB Not Supported!"`.
2. **`octvb5::octvb5` (`0x6ab6e0`):** Removes internal `octvb_support()` check and error dialog; unconditionally constructs `OCTVB_NVL` and lazily allocates `GLOBAL_NVL_MEM_CFG`.
3. **`vf_points_nvl::vf_points_nvl` (`0xa207c0`):** Calls and discards `GET_OC_MISC_CONFIG_DATA()`, removes `MY_DEVICE_MGR::is_ec_present()`, `"VZEDC"` board check, and `new NVL_ADC_READER(...)`. The ADC pointer remains `nullptr` in R8, forcing `vf_points_nvl::vf_update()` to read `MSR 0x196` via `Rd_Core_Pll_Ratio_Voltage_New`.
   - **Verified R8 Contrast:** `intel_vf_curve::intel_vf_curve` (`0x8f6680`) was **not** modified in R8 — it still checks `(GET_OC_MISC_CONFIG_DATA() & 0x44) != 0x44 && is_ec_present() && board.find("VZEDC") == npos` and allocates `NVL_ADC_READER`.

---

## 3. Hardware Bitfields, Constants & S11.0.10 VF Offset Codec

### 3.1 Key Verified Register Formats

- **`MSR 0x150` OC Mailbox (`IA32_OC_MAILBOX`):** `lo32` (`EAX`) = payload, `hi32` (`EDX`) = command + `RUN_BUSY` (bit 31) + completion status (`hi32[7:0]`, `0x00` = success).
  - `octvb_support()`: `0x80000124` -> supported when `(~hi32 & 1) != 0`.
  - `Rd_intel_bclk_ocmb()` (`0x37e460`): `0x80000005` -> `static_cast<double>(static_cast<float>(lo32) / 1000.0f)`.
  - `OCTVB_ARL` Temp A / Temp B: TRL `0x80000124/0x80001124` (R) & `0x80000125/0x80001125` (W); Per-core `0x80000024/0x80001024` (R) & `0x80000025/0x80001025` (W), ID in bits `[23:16]`.
  - `OCTVB_NVL` Temp A / Temp B: CU0 TRL `0x84000024/0x94000024` (R) & `0x84000025/0x94000025` (W); CU1 TRL sets bit 21 (`0x84200024/0x94200024`, `0x84200025/0x94200025`); Per-core `0x80000024/0x90000024` (R) & `0x80000025/0x90000025` (W) with 13-bit `cid << 13`.
  - `NVL_MEM_CFG::{Get,Set}_OcTurboRatioLimits` (`0x2cae60` / `0x24d810`): 8 slots `i = 0..7`, `Get` opcode `0x2a`, `Set` opcode `0x2b` with commit bit 28 (`1 << 28`) on `i == 7`, E-core select bit 26 (`1 << 26`), CU field `<< 21` (`((cu << 8) << 13) & 0xffe000`, `0x00200000` for CU1 via `[r15+0xe18]=8`), slot index `<< 8`, `dataLo = ratio | (coreCount << 8)`.
  - VF Points: Legacy/ARL `0x80000010`/`0x80000011` (`pt = 1..15` at `<< 16`, `domain` at `<< 8`); NVL `0x84000032`/`0x84000033` (**0-based** `pt = 0..15` at `<< 27`, `cid` at `<< 13`, `domain` at `<< 8`).
- **`MSR 0x196` (`Rd_Core_Pll_Ratio_Voltage_New`, `0x38fac0`):**
  - `freq_mhz = (lo32 & 0xffff) * 16.67`
  - `volt_mv = static_cast<int>(((lo32 >> 16) & 0xffff) * 2.5)`
- **PCode Mailbox (`MSR 0x607` -> `1000 us` -> `MSR 0x608`):**
  - `GET_OC_MISC_CONFIG_DATA`: `0x80000037`
  - `Get_ACDCLL`: `0x80000118` -> `ac_mOhm = lo[15:0] * 1000 * 2^-20`, `dc_mOhm = lo[31:16] * 1000 * 2^-20`.
- **`target_diesense` `rd_ll()` LLC Jump Table (`0x1688990` / `0x16889b4`):**
  - `1 -> 1.7`, `2 -> 1.46`, `3 -> 1.1`, `4 -> 0.98`, `5 -> 0.73`, `6 -> 0.49`, `7 -> 0.24`, `8 -> 0.01` mOhm (all other values return `false`).
- **`octvb5` 3-Tier Piecewise `Boost Until This MHz->` Curve (`0x6af9e0`):**
  - `< 6050 MHz`: base `405.928569`; `[6050, 6150) MHz`: base `400.0`; `>= 6150 MHz`: base `396.0`.
  - `tempA = min(100, (base - freq * 0.061429 - idx * 4.0) + 10)`, `tempB = (base - freq * 0.061429 - idx * 4.0) + 20` (if `tempB > 100 || int(tempB) == int(tempA)`, `tempB = min(105, tempA + 5)`).

### 3.2 S11.0.10 VF Offset Codec (`lo32[31:21]`)

`s05DecodeVfOffsetMv` and `s05EncodeVfOffsetLo32` support both:
- **`VfCodecVariant::SafeExact` (default in `SafeHardwareWrite`):** True 11-bit two's complement sign extension (`steps = (raw11 & 0x400) ? raw11 - 2048 : raw11`), symmetric round-to-nearest (`llround(steps * 1000.0 / 1024.0)` and `llround(mv * 1024.0 / 1000.0)`), range-checked `[-1000, +999]` mV (`-ERANGE` outside), achieving exact identity round-trip across all 2,000 integer millivolt steps.
- **Forensic ELF Variants (`ElfLegacyCoreTrunc`, `ElfRoundingWithSub1`, `ElfRoundingWithCallerP1`):** Reproduce all 19 verified decode vectors and 16 verified round-trip vectors bit-for-bit, including `invertBits<int>` (`0x398220`) leading-zero truncation on `0x401..0x5ff`, `0x7ff -> +1 mV` sign-flip (`0x39f377`), `Wr_VFPoint_offset` `-1000 mV -> 0xffe00000` wraparound (`0x382310`), and non-core `v - 1` subtraction (`+1 mV -> 0`).

---

## 4. Dual-Mode Policy & All 22 Verified Hazards

Every subsystem accepts `S05ExecutionMode::SafeHardwareWrite` (**default**) vs `S05ExecutionMode::FaithfulElfReplay` (**opt-in**):

| # | Hazard / Quirk | `SafeHardwareWrite` (Default) | `FaithfulElfReplay` |
|---:|---|---|---|
| 1 | `ocmb_unbounded_run_busy_spin` | Finite `maxBusyPolls` via `R8Clock`; `-ETIMEDOUT`/`-ECANCELED` | Same bounded poll (never hangs) |
| 2 | `octvb_arl_unpolled_back_to_back_wrmsr150` | Polls `RUN_BUSY` & checks status after every write | Back-to-back unpolled writes |
| 3 | `wr_octvb_vec_hardcoded_8_rows` | Dynamic `1..10` rows | `-ERANGE` on `<8`, caps at 8 rows |
| 4 | `wr_octvb_vec_drops_binsB` | Explicit 3-col CML (`binsB=0`) vs 4-col ADL+ | Identical |
| 5 | `wr_octvb_vec2_redundant_double_write` | Single verified write | Double write + `delayUs(3000)` |
| 6 | `octvb4_plus1_boost_adds_2_to_1ad` | `+1` to both `Rd1AD` & per-core | `+2` to `Rd1AD`, `+1` per-core |
| 7 | `octvb5_plus2_boost_forgets_to_update_cu_ratios` | Updates `ratios_cu` by `+2` | Leaves `ratios_cu` unmodified |
| 8 | `octvb4_octvb5_dead_scrollbar_paintEvent_drift` | Audited safe `QScrollArea` (`mutatesChildGeometryInPaint=false`) | Flags legacy paint-drift hazard |
| 9 | `octvb5_btn7_no_applied_popup` | Populates `"Settings"` / `"Applied"` | Empty dialog strings |
| 10 | `octvb_arl_set2_tempB_clamp_100_vs_105` | Clamps scalar `tempB <= 105` | Clamps scalar `tempB <= 100` |
| 11 | `vfpt_invertBits_leading_zero_truncation` | True 11-bit two's complement (`0x401 -> -999`) | Exact `s05ElfInvertBits` corruption |
| 12 | `vfpt_minus_one_step_sign_flip_to_plus_1mv` | `0x7ff -> -1 mV` | `0x7ff -> +1 mV` (rnd) / `0` (trunc) |
| 13 | `vfpt_core_writer_minus_1000mv_wrap` | `-1000 mV -> 0x80000000` | `-1000 mV -> 0xffe00000` |
| 14 | `vfpt_other_writers_v_minus_1_offset` | Exact round-to-nearest (`+1 mV -> 0x00200000`) | Per-writer `v - 1` + caller `+1` |
| 15 | `vfpoints_ring_nvl_1based_off_by_one` | 0-based `0..15` on NVL Ring (row 15 -> pt 15) | `(row + 1) & 0xf` (wraps row 15 -> pt 0) |
| 16 | `wr_vfpt_ring_nvl_drops_domain2` | Always preserves domain `2` (`0x200`) | Drops `0x200` on NVL (writes Domain 0) |
| 17 | `vf_points_nvl_double_connect_slots` | Single-connect (`slotDispatchCount = 1`) | Double-connect (`slotDispatchCount = 2`) |
| 18 | `vf_points_nvl_dead_populate_vf_points_null_deref` | Null-safe `-EINVAL` guard; excluded from dispatch | Returns `-EFAULT` witness |
| 19 | `vf_curve_nvl_only_blocks_on_optin` | Blocks on `ocLock \|\| !ocEnable \|\| !ocOptIn` (`-EACCES`) | Opens when `ocOptIn == true` |
| 20 | `vf_curve_get_vid_finish_nvl_triple_get_no_restore` | RAII restore via `Set_OcTurboRatioLimits` (even on cancel!) | 3x `Get_OcTurboRatioLimits`, 0 `Set` |
| 21 | `vf_curve_sortit_breaks_fv_pairing` & `arl_csv_discarded` | Paired `(freq, volt)` sort & ARL/NVL `PC_VF_Curve.csv` | Decoupled bubble sorts & empty CSV |
| 22 | `vf_trace_ui_thread_usleep_1s` & `dtor_thread_leak` | Non-blocking `-EAGAIN` (`0 us`) & RAII `shutdown()` | Reproduces `delayUs(1000000)` stall |

---

## 5. Modular Board Panel Registry (`r84S05Actions()`)

Exported by value as `PanelActionTable octool::core::r84S05Actions()` for 1-line Wave Integrator hookup into `gui/core/board_panel.cpp::findR8PanelAction()` with zero edits to `decodeCapture()`:

| # | `board` | `name` | `editable` |
|---:|---|---|---:|
| 1 | `"z790"` | `"s05-octvb-cml-apply"` | `true` |
| 2 | `"z790"` | `"s05-octvb3-apply"` | `true` |
| 3 | `"arl"` | `"s05-octvb4-apply"` | `true` |
| 4 | `"nvl"` | `"s05-octvb5-apply"` | `true` |
| 5 | `"z790"` | `"s05-vfpoints-core-apply"` | `true` |
| 6 | `"global"` | `"s05-vfpoints-ring-apply"` | `true` |
| 7 | `"arl"` | `"s05-vfpoints-arl-apply"` | `true` |
| 8 | `"nvl"` | `"s05-vfpoints-nvl-apply"` | `true` |
| 9 | `"z790"` | `"s05-target-diesense-propose"` | `true` |
| 10 | `"global"` | `"s05-vf-curve-sweep"` | `false` |
| 11 | `"global"` | `"s05-vf-trace-poll"` | `false` |

All 11 decoders strictly enforce `result.pciVendor == 0x8086` (rejecting AMD captures), validate numeric edits and index bounds, enforce read-only semantics on actions #10 and #11, and return `-EACCES` on locked OC gates in `SafeHardwareWrite`.

---

## 6. Verification Status

- **MSVC 19.44 (`/W4 /WX`, `/FI.../test_assertions.h`, `.tmp-codex/dev-r84-s05/`):** Built cleanly (0 warnings, 0 errors); 7/7 scenario groups passed via `run_no_popup.py`; PE import audit `bad_dynamic = 0` (`KERNEL32.dll` only).
- **Clang 23.1.7 (`-std=c++11 -O2 -Wall -Wextra -Werror -UNDEBUG -static`, `.tmp-codex/dev-r84-s05/`):** Built cleanly (0 warnings, 0 errors); 7/7 scenario groups passed via `run_no_popup.py`; PE import audit `bad_dynamic = 0` (0 dynamic `libunwind.dll`/`libc++.dll`/`libwinpthread-1.dll`).
- **Mutation Verification:** 10 critical safety guards (`SafeExact` `0x7ff` sign, NVL Ring 0-based index, `Wr_VFPoint_offset_ring` domain 2, `OCTVB_ARL` `RUN_BUSY` polling, `octvb4` `+1 Boost` `Rd1AD`, `octvb5` `+2 Boost` `ratios_cu`, NVL turbo restore, `"global"` AMD vendor rejection, paired `(freq, volt)` sort, ARL/NVL per-core CSV) mutated and verified to fail before re-verifying intact pass.
- **未运行，等 CI / Linux VM:** Full CMake/qmake Wave Integrator wire-up, Linux GCC/Clang ASan+UBSan, Linux Qt5 GUI compilation, and physical Intel hardware validation.

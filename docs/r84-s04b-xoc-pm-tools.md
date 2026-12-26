# R8.4-S04b: Intel XOC, Monitoring (`intel_pm0`/`2`/`3`), and Perf/HGS/HEDT/Tier-2 Tools

## 1. Overview & Disjoint Module Ownership

Slice `R8.4-S04b` implements the strict C++11, Qt-free, mockable core logic for **Groups D, E, and F** of the Intel R8 subsystem (**20 Qt5 classes** total), plus the modular board-panel registry export `octool::core::r84S04bActions()` (**16 offline capture actions**):

- **Core Header:** [r84_s04b_xoc_pm_tools.h](../gui/core/r84_s04b_xoc_pm_tools.h)
- **Core Implementation:** [r84_s04b_xoc_pm_tools.cpp](../gui/core/r84_s04b_xoc_pm_tools.cpp)
- **Unit & Mutation Test Suite:** [r84_s04b_core_test.cpp](../gui/tests/r84_s04b_core_test.cpp)
- **Interface Contracts:** Composes [board_panel_registry.h](../gui/core/board_panel_registry.h) (`PanelActionTable` returned by value matching `board_panel.cpp::findR8PanelAction`) and [r8_hw_transport.h](../gui/core/r8_hw_transport.h) (`R8Clock`, `R8LowLevelBus`, `R8SmbusI2cTransport`, `R8VrmController`).

All hardware transactions go through injectable interfaces (`R8LowLevelBus`, `R8VrmController`, `R8SmbusI2cTransport`, `IgclAdapter`, `ProfileStore`, `PlatformEnv`, `PlatformMemCfgSeam`) with zero OS-specific headers and zero live hardware side effects in tests.

---

## 2. Covered Classes (20 Classes across Groups D, E, F)

### 2.1 Group D — Extreme-OC (XOC) Dialogs (4 Classes)

| Class | Core Controller | Key Hardware & R8 Specification |
|---|---|---|
| `adl_xoc` | `AdlXocController` | LN2 cold-bug `patchitIn`/`patchitOut` triggers strictly when `xocRiskyChecked && core0TempC == 0 && vcore in (1250, 2049]`: writes `2050 mV` (`0x802`) to `vrm6926`, sleeps `100 ms`, wraps `MSR 0x1ad` + OCMB `0x80000010/11` + `patch_adl_avx` (`0x8000001b`, `0x400`), sleeps `100 ms`, and restores saved VCore. Supports `MSR 0x650`, ring downbin disable + `MSR 0x620`, IVR SA (`0x80000410/11`), IVR L2 (`0x80000510/11`), and 7-line `.sav` profiles. |
| `arl_xoc` | `ArlXocController` | Initializes `MSR 0x770` (`hwp_en`), misc OC/TVB disables, granular step probe (`0x80000026`), `1620 mV` (`0x654`) max voltage limit on domains `0..7`, `MSR 0x199`, and `VRM_PARENT(0x78a)`. Supports granular P-core stepping, `MSR 0x650`, ring `0x80000210/11` (`0x20300` fallback) + `MSR 0x620`, EC-SMBus `0x22:1` (`1800 mV` base, `10 mV/step`, bit 7 negative sign), **Q04 E-core voltage target fix**, and 8-line `.sav` profiles. |
| `gnr_xoc` | `GnrXocController` | Initializes `VRM_PARENT(0x78c)` with defaults (`optimismScale=100`, `maxVoltageMv=1200`, `maxFreqMhz=5500`, `minFreqMhz=5400`), manual VCore clamp `<= 3000 mV` (`0xbb8`), UFS ring stepping, `-110C R23` per-core sweep (`3000..maxFreq` step `100 MHz`), **`xoc_set()` callback signal**, and **Q08 NaN / 3rd curve threshold fix**. |
| `nvl_xoc` *(R8 Changed)* | `NvlXocController` | Implements all **7 R8 diffs**: (1–2) removes legacy `vrm2971` and unifies `VRM_PARENT` ID selection (`checkVrmCode == 0x16 ? 0x0b56 : 0x054c`) for init/refresh; (3–4) `PB5`/`PB6` ring step updates `label_14` text and CCD0/CCD1 UFS; (5–7) `PB9`/`PB7` clamp VCore `<= 2400 mV` (`0x960`), substitute `rd_fused_pcratio(core) + 1` when current OCMB ratio byte is `0`, set override mode bit 20 (`0x100000`), automatically step down `-10 mV` on OCMB status `0x12` (bounded retry loop), drive EC-SMBus `0x22:1` + Ring CCD0/1, and round-trip 8-line `.sav` profiles. |

### 2.2 Group E — Intel Monitoring & Workers (7 Classes)

| Class(es) | Core Types | Key Hardware & R8 Specification |
|---|---|---|
| `intel_pm0` | `IntelPm0Monitor` | Fixed `1000 ms` (`0x3e8`) poll interval, `MSR 0x8b`/`0x1ad`/`0x650`/`0x611` static snapshot, BCLK `0.0 -> 100.0 MHz` fallback, `MSR 0x198` ratio/VID (`((uint16_t)edx * 1000) >> 13`), optional ARL granular minus subtraction, `MSR 0x19c` DTS temp, `MSR 0x64f`/`0x6b1` clipping logs, tabular formatting, and scroll-bar preservation. |
| `intel_pm2`, `intel_pm2_worker`, `intel_pm2_worker2` | `IntelPm2Monitor`, `IntelPm2Worker`, `IntelPm2Worker2` | Two-worker GNR-SP monitoring pipeline (`readPm1Telemetry` + `MSR 0x198`/`0x19c` per-core sampling + `restretchCount`). Fixes **Q11** by replacing the unbounded OCMB `0x8000001c` busy spin in `onPm2Done` with a finite `200`-poll cap returning `-ETIMEDOUT`. |
| `intel_pm3`, `intel_pm3_worker`, `intel_pm3_worker2` *(R8 Changed)* | `IntelPm3Monitor`, `IntelPm3Worker`, `IntelPm3Worker2` | Nova Lake R8 monitor: `init` probes `MSR 0x196` (`Rd_Core_Pll_Ratio_Voltage_New`, setting `pllFastPathFlag = 0x0101` when `freq != 0.0`) and prompts `"Question" / "Voltage by VID or by ADC (Slower) ?"` on `"VZEDC"` boards to enable `NVL_ADC_READER2`; `onPm2Done` injects ADC rails at indices `0x25`/`0x26` (2-CCD) or `0x1e` (1-CCD) and polls NVL phys-ID routed OCMB `0x8000001c` strictly when `tick % 15 == 0` with a `200`-iteration (`0xc8`) cap; `worker2` uses `MSR 0x196` (`(eax & 0xffff) * 16.67` MHz, `(eax >> 16) * 2.5` mV) with automatic fallback to `MSR 0x198` (`ratio - granular/100.0`) whenever `freq == 0.0`. |

### 2.3 Group F — Perf Bias, HGS, Perf Metrics, HEDT & Tier-2 Tools (9 Classes)

| Class | Core Type | Key Hardware & Specification |
|---|---|---|
| `intel_perfbias` | `IntelPerfBiasTool` | Reads/toggles `MSR 0x48` (`IA32_SPEC_CTRL`) bit 1 (STIBP) across all logical CPUs with `1000 us` per-core delay, preserving all unrelated bits. |
| `arl_perf_bias` | `ArlPerfBiasTool` | Exact 64-bit `MSR 0x48`, `MSR 0x1a4`, and E-core `MSR 0x1320..0x1327` tables for all **8 presets** (`GB bias`, `R23 CB bias`, `3D Mark`, `YCruncher 1B`, `YCruncher 2.5B`, `R24 CB bias`, `7Zip`, `Default`), including `ecore_cnt == 0` fallback. |
| `gnr_sp_perf_bias` | `GnrSpPerfBiasTool` | Exact `(0x6d, 0xcd, 0x1a9)` tables for all **8 presets** (including `SevenZip == CbBias` and sticky `0x6d` omission on `GpuPi`/`Default` — Q19), optional cache flush seam, per-core L1 invalidation (`MSR 0x10b |= 1`), and per-core LLC invalidation (`MSR 0x98 = 0xffffffffffffffff`). |
| `intel_hgs` | `IntelHgsTool` | `CCP0..11` support probe and read/write via OCMB `0x80000026`/`0x80000027` (`row << 8 | cls << 16`, `perf | ee << 8 | perfNoOverride << 30 | eeNoOverride << 31`), with bounded polling (Q11/Q12). |
| `intel_perf_metric` | `IntelPerfMetricTool` | `2000 ms` poll cadence, `MSR 0x345[15]` capability gate, exact enable/disable bit masks on `MSR 0x38f`/`0x38d`/`0x3f1`/`0x3f2`, `MSR 0x329` sampling, and **Q09** `0..100%` Top-Down normalization + corrected Intel SDM headers + working `clearStats()`. |
| `intel_hedt_window` | `IntelHedtWindowTool` | Normal Linear Skew (`+5 mV` bump when `< max_vid - 5`), Conservative Mid Skew (`lin + (int)(V_target - lin) / 2`), Ratio Skew `k = (int)((100 - min(pct, 100)) / 100.0 * N)` split, and **Q14/Q15/Q16** Safe-mode fixes. |
| `freq_valid` *(Tier 2)* | `FreqValidTool` | Saves `MSR 0x1ad`/`0x1ae`/`0x650`/`0x19a`, executes base -> target -> spike (`3.1 s + 10 ms + 1 s + 3.0001 s`) -> restore sequence, fixes **Q02** by routing `"cpuz_x64.exe"` lookup through `PlatformEnv::findWindowByName`, and clears `MSR 0x19a` bits `{0, 1, 4}` (`&= ~0x13`) on close. |
| `intel_report_ui` *(Tier 2)* | `IntelReportUiTool` | Evaluates all **16 OC Concern heuristics**, appends all **15 GNR-SP `print_*` sections** when `isGnrSp`, and writes via `ProfileStore` with configurable path (Q20). |
| `arc_oc` *(Tier 2)* | `ArcOcTool` | Wraps `IgclAdapter` (`LinuxStubIgclAdapter` models `0x40000026` / `0x40000001`), fixes **Q01** by returning `-ENODEV` cleanly instead of calling `exit(0)`, and scales `lockVoltV * 1000.0` & `powerLimitW * 1000.0` on apply. |

---

## 3. Dual-Mode Execution & `legacy_quirk` Safeguards

Default execution mode is `ExecutionMode::SafeHardwareWrite`. `ExecutionMode::FaithfulElfReplay` is opt-in for differential ELF trace tests only.

| Quirk | Routine | `FaithfulElfReplay` Behavior | `SafeHardwareWrite` Fix (Default) |
|---|---|---|---|
| **Q01** | `ArcOcTool::init` | Sets `fatalExitRequested = true` (`exit(0)` witness without exiting process) | Returns `-ENODEV` + `"Error" / "No Device!"`, `fatalExitRequested = false` |
| **Q02** | `FreqValidTool::applyValidation` | Records `UbFallthroughStub` witness (no crash) | Calls injected `PlatformEnv::findWindowByName` seam cleanly |
| **Q04** | `ArlXocController::applyVoltages` | Checks `ecoreV` non-empty, reads `pcoreV`, writes P-cores twice | Reads `ecoreV` and writes E-cores (`isPCore == false`) |
| **Q08** | `GnrXocController::predictMinus110CR23Voltage` | Unreachable 3rd branch except on `NaN` | Rejects `NaN`/`Inf` (`-EINVAL`) + reachable 3rd curve above `midCurveThresholdMhz` |
| **Q09** | `IntelPerfMetricTool::sample` / `clearStats` | Raw `0..255` bytes, reversed SDM labels, no-op `clearStats` | Normalized `0..100%`, correct Intel SDM headers, functional `clearStats` |
| **Q11** | `OcmbMailbox` / `IntelPm2Monitor` / `IntelHgsTool` | Extended cap + sets `unboundedSpinWitnessed` (`"Q11"`) | Strict finite `maxPolls` (default `200`) returning `-ETIMEDOUT` |
| **Q12** | `setGranularFrequencyMinus` / `IntelHgsTool::writeRow` | Fire-and-forget `0x80000027` write (0 post-write polls) | Bounded completion poll + non-zero OCMB status error check |
| **Q14** | `IntelHedtWindowTool` dialogs | Preserves `"Satus"` typo | Uses `"Status"` |
| **Q15** | `IntelHedtWindowTool::applyRatioSkew` | Writes full `baseRatio` to all cores in `Wr_150maxratioPC` | Writes matching per-core target (`baseRatio` vs `baseRatio - 1`) |
| **Q16** | `IntelHedtWindowTool::startHotkeyLoop` | Silent no-op (`0`) | Explicit `-ENOTSUP` |
| **Q19** | `GnrSpPerfBiasTool::apply` | Replays 2-MSR (`GpuPi`/`Default`) & `SevenZip == CbBias` | Records `"Q19"` explicitly on sticky `MSR 0x6d` / alias presets |
| **Q20** | `IntelReportUiTool::saveReport` | Hardcodes `"report.txt"` | Uses caller-provided `targetPath` (default `"report.txt"`) |

---

## 4. `r84S04bActions()` Registry Actions (16 Entries)

`octool::core::r84S04bActions()` returns `PanelActionTable` by value matching `board_panel.cpp::findR8PanelAction`, registering all 16 actions exclusively on valid `board_panel.cpp` board names (and rejecting non-empty `edits` on all 5 read-only actions):

- **`z790` (1):** `adl_xoc` (editable)
- **`arl` (2):** `arl_xoc` (editable), `arl_perf_bias` (editable)
- **`nvl` (2):** `nvl_xoc` (editable), `intel_pm3` (read-only)
- **`global` (11):** `gnr_xoc` (editable), `intel_pm0` (read-only), `intel_pm2` (read-only), `intel_perfbias` (editable), `gnr_sp_perf_bias` (editable), `intel_hgs` (editable), `intel_perf_metric` (read-only), `intel_hedt_window` (editable), `freq_valid` (editable), `intel_report_ui` (read-only), `arc_oc` (editable)

---

## 5. Verification Summary

- **MSVC 19.44 (`/W4 /WX`, `/FItest_assertions.h`, linked against `octool_core.lib`):** 0 warnings, 0 errors; `11/11` scenario groups passed via `run_no_popup.py`.
- **Clang 23.1.7 (`-std=c++11 -O2 -Wall -Wextra -Werror -UNDEBUG -static -pthread`, linked against `liboctool_core.a`):** 0 warnings, 0 errors; `11/11` scenario groups passed via `run_no_popup.py`; PE import audit confirmed `0` dynamic `libunwind`/`libc++`/`libwinpthread` dependencies.
- **Mutation Verification (8 critical guards):** Verified breaking each guard (`Q01`, `Q02`, `Q04`, `Q08`, `Q09`, `Q11`, `nvl_xoc <= 2400 mV` clamp, `intel_pm3 tick % 15`) causes immediate test failure, and the intact tree passes 100%.
- **Not run locally (deferred to Wave Integrator / Linux VM CI):** CMake/qmake project file registration (`r8_core_sources.cmake`, `r8_core_tests.cmake`, `r8_gui.pri`, `board_panel.cpp`) and Linux Qt5 GUI build.

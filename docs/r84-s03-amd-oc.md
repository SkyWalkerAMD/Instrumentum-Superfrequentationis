# R8.4-S03 AMD CPU Tuning, V/F Characterization, OC Utilities & Strix Halo PM/Monitor Core

## 1. Scope & File Inventory

This module provides a portable, strict C++11 clean-room core (`gui/core/r84_s03_amd_oc.{h,cpp}`) with zero Qt or OS driver headers, covering all **17 `R8.4-S03` Qt classes** (7 UI panels/dialogs and 10 `QThread` workers), the companion **Strix Halo `AMD_PM_LOG` & `amd_am3` R8 diffs**, and all **8 `MainWindow` launch slots** recovered from the New Linux ELF (`octool-linux/octool`, SHA-256 `75c193b7cff684d8ccfb5550fbfa66acbebccf036fee338dfb1ee3529f34b5d6`) compared against the Old Linux ELF (`dist/octool-linux.zip :: octool-linux/octool`, SHA-256 `44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10`).

| File | Role |
|---|---|
| [`r84_s03_amd_oc.h`](../gui/core/r84_s03_amd_oc.h) | Public C++11 structs, mockable `R8AmdSmuTransport` facade, controllers for all 17 S03 classes + Strix Halo PM/AM3 extensions, and `PanelActionTable r84S03Actions()`. |
| [`r84_s03_amd_oc.cpp`](../gui/core/r84_s03_amd_oc.cpp) | Clean-room dual-mode (`SafeHardwareWrite` vs `FaithfulElfReplay`) implementation and all 11 offline capture decoders registered with [`board_panel_registry.h`](../gui/core/board_panel_registry.h). |
| [`r84_s03_core_test.cpp`](../gui/tests/r84_s03_core_test.cpp) | Mock-backend unit, bounds/error-path, quirk-parity, and mutation-verification test suite. |

> **Calibration & Zero-Fabrication Invariant:** Raw IEEE-754 binary32 Strix Halo PM words and empirical regression models (`xfr_sim` / `amdvf`) decoded directly from the ELF always carry `same_boot_verified = false`, `physical_unit_verified = false`, and `empirical_model_unverified = true` until validated on physical hardware.

---

## 2. Covered Classes & Verified R8 Diffs

### 2.1 All 17 `R8.4-S03` Classes
1. **`cpufunctions`** (`0x1028` B, 12 tabs, 50 slots — **14 functions changed in R8**):
   - **Tab 1 (`Per CCX OC`)**: R8 adds Strix Halo TDC VDD via `MP1_C2PMSG(0x38)` (skipping `0x38` on the THM path), routes GPT/Strix Halo Curve Optimizer directly to `smu_cmd2(0x4c)` (all-core) and `smu_cmd2(0x4b)` (per-core packed `(ccd<<28)|((core&0xf)<<20)|(val&0x0f0fffff)`), adds a Strix Halo/GPT guard on Fmax boost override, removes the deleted `get_percore_power_offset()` call, and toggles dynamic memory (`AMD_PBO::toggle_dynamic_mem`).
   - **Tab 2 (`One Core Valid`)**: Per-core frequency (`one_core_freq2`) + optional OC VID (`Wr_ocvid`).
   - **Tab 3 (`SMN Mailbox`)**: Constructor filters `"GfxVidMargin"` out of `SMN_Cmd_list()` and appends `"Strix Halo TDC VDD 0x38"`. Supports all 4 subpanels: BIOS SMU (`smu_cmd2`), `MP1_C2PMSG` (16-entry `0x40..0x4f` Phoenix/GPT LUT with `0x4a -> 0x38` and R8 deterministic `r15d = 0x0f` fallback in Replay vs `-EINVAL` in Safe), generic `TEST_SMC_MSG`, and per-core `CSWTCH.945` (`0..7` → `TEST_SMC_MSG`, `8..11` → `MP1_C2PMSG`). `formatAmdSmuFailureCode()` preserves exact ELF strings including trailing spaces on `0xfd` and `0xfe`.
   - **Tab 4 (`Frequency Hot Key`)**: R8 expanded `on_amdhk_start_clicked` (`5 -> 119 B`) to start a 50 ms timer into `on_amdhk_hotkeyslot`, which remains a 5-byte Linux no-op stub. `SafeHardwareWrite` provides explicit event-driven `triggerAmdHotkey()` dispatch while `FaithfulElfReplay` witnesses `cpufunctions_amdhk_linux_noop_timer`.
   - **Tab 5 (`Perf Bias`)**: Decodes and replays all **16 radio presets**, including **NEW R8 `AIDA`** (`0xC00110E9 = 0x6085010000`, `0xC00110EA = 0x30640000002e`), **NEW R8 `7 Zip 8-Dimm`** (`flushCacheX3d()` pre/post + 13 MSRs), updated Zen5 `Defaults` (`0xC00110E9 = 0x23304ce0002`, `0xC00110EA = 0x107400650053`), and exact `GLOBAL_IS_SHIMADA` `0xC001102d` gating (`0xC001102d` written only when `isShimada == true` across the 8 inline benchmark loops; unconditional in `Wukong`/`Cyberpunk`).
   - **Tab 6 (`Skew Ratios`)**: 4-quadrant CCX frequency application.
   - **Tab 7 (`CCX Profiles`)**: 16-CCX `.sav` serializer/parser and single ordered apply in `SafeHardwareWrite` vs double `CCX0` write in `FaithfulElfReplay`.
   - **Tab 8 (`FCH CGPLL`)**: All 3 BCLK backends (Internal FCH MMIO, Direct FD0 ClockGen, EC-SMBus `0xd2:0x10` with `div == 0` guard and `writeEcRamByte(bank=2, offset=0xc0, value=1)` matching `EC::Wr_ECRAM(reg=0xc0, bank=2, val=1)`).
   - **Tab 9 (`PStates`) & Tab 10 (`SMUIO`)**: MSR `0xC0010064..0xC001006B` + `MSR_HWCR` `0xC0010015` bit 25 (`CpbDis`), and PCI-config bitfield RMW with empty-input `"Nothing to Write!"` guard.
   - **Tab 11 (`CPU SMB`) & Tab 12 (`CPU I2C`)**: R8 FCH SMBus controller selector (`portIndex == 0` vs `1`), plus exact ASUS legacy DRAM voltage 10 mV/step signed-offset encoding (`500..2200 mV` clamped `0xc6..0x64`, `1200 mV = 0x00`) across `0x22:03` (Crosshair VIII), `0x28:03` (Zenith II AB), and `0x22:02` (Zenith II CD).
2. **`percore_cppc`** (`0x1b0` B): Decodes/encodes MSR `0xC0010064` (P0) and `0xC00102B3` (CPPC Max/Nom/Des/EPP), fixing the `dfs == 9` divisor bug (`1.25` → `9 * 0.125 = 1.125`) and guarding `dfs == 0`, `nomPerf == 0`, and `p0 <= 25` against `SIGFPE`.
3. **`clkstretch`** (`0xd50` B): 20-sample clock-stretch detector (`c0 > 90.0f` and `setGhz > effGhz + 0.025`), replacing untracked repeated `QTimer` allocations with a single tracked state machine.
4. **`slip`** (`0xb0` B): 16-CCX OC Slipper fixing both the dead Linux `GetCPULoad() == 0.0f` stub (via injected CPU load) and the 18-vs-19 line `.sav` loader misalignment that forced `"Manual"` mode, with guaranteed `setOcMode(false)` rollback on over-temp or transport error.
5. **`amd_bycore`** (`0x120` B): 3-tab dynamic governor (Loaded Cores `c0 > 30.0f`, Package Power W, 2/4-CCX Max Temp) with bounds-checked 6-column `profile.csv` codec.
6. **`xfr_sim`** (`0xe00` B): `92.0°C` `temp_guard` (fallback `3600 MHz`, `1280 mV`, OC disable; recovery at `<= 92.0°C`), exact decoded 41-entry (`>8` cores) and 29-entry (`<=8` cores) `calculate_vid` tables clamped to `[0.0, 1.55]` V, `calculate_freqc`/`calculate_voltc`/`calculate_freq2`, and complete `xfrloop` + `xfrloop2` disconnect on close.
7. **`amdvf`** (`0x2a20` B) + **10 `QThread` workers** (`AMD_VF_Group_Thread`, `AMD_VF_Working_Thread`, `AMD_VF_Working_Thread2`, `AMD_VF_percore_Reading_Thread`, `AMD_VF_percore_Reading_Thread2`, `Reader_Thread`, `Reader_Thread_aff`, `Trace_Thread`, `Working_Thread`, `Working_Thread_aff`):
   - Platform detection (`1022:14d8` Raphael, `1022:14a4` TR5+Raphael, Ryzen 7000 12-SKU brand matcher), all 13 button dispatches, MSR `0xC0010293` decode (`fid * 200 / did` MHz with `did == 0` guard; SVI3 `vid * 5 + 245` mV), `scaleit` / `get_output` / `get_output_norm` fixed-point LUT evaluators, `All-Round Perf` score `1100.431 - 24.34 * elapsedSec`, `calculate_voltc` (`* 1.04605`, floor `930.0` mV), CSV export (`all_core_vf.csv`, `co_vf.csv`, `per_core_vf.csv`, `d1.csv`), atomic `threadsLeft`, and clean worker shutdown fixing `closeEvent`'s `this->deleteLater()` leak.

### 2.2 Strix Halo `AMD_PM_LOG` 12-Group Byte-Offset Map & `amd_am3` Diffs

`detectAmdPlatformContext()` detects Strix Halo (`1022:1507` -> `isStrixHalo = true, isGpt = true`) and GPT (`1022:1122`). `readStrixHaloPmTable()` decodes all 12 proven byte-offset groups via overflow-checked `r8MmioRead()`:

| Group | Field | Count | Start Offset | End Offset (excl.) | Gap After |
|---:|---|---:|---:|---:|---|
| 1 | `powerThermalRails` | 69 | `0x000` | `0x114` | `0 B` |
| 2 | `vddCcdTelemetry` | 10 | `0x114` | `0x13c` | `0 B` |
| 3 | `socTelemetry` | 5 | `0x13c` | `0x150` | `+4 B` (`0x150` skipped) |
| 4 | `residencyThrottle` | 47 | `0x154` | `0x210` | `+0x90 B` (`0x210..0x29f` skipped) |
| 5 | `voltageLimits` | 24 | `0x2a0` | `0x300` | `0 B` |
| 6 | `dfPstatesFabric` | 31 | `0x300` | `0x37c` | jump to `0x4e0` |
| 7a | `clocksTarget` | 14 | `0x4e0` | `0x518` | jump to `0x544` |
| 7b | `clocksActual` | 14 | `0x544` | `0x57c` | jump to `0x694` |
| 8 | `gfxDpm` | 8 | `0x694` | `0x6b4` | jump to `0x6d4` |
| 9 | `npuclkDpm` | 8 | `0x6d4` | `0x6f4` | jump to `0x8f4` |
| 10 | `peakAggregate` | 5 | `0x8f4` | `0x908` | jump to `0xb6c` |
| 11 | `perCcx` | 9 | `0xb6c` | `0xb90` | jump to `0xbb0` |
| 12 | `perCore` | `17 × N` | `0xbb0` | `0xbb0 + 68·N` | — |

`projectAmdAm3View()` splits Strix Halo telemetry into 6 dual-rail labels (`"VDD Voltage/Current/Power"`, `"CCD Voltage/Current/Power"`) and caps `throttleResidencies` at **32 entries** (`0..31` = `CCD0` + `CCD1`, excluding Strix Halo `GFX` entries `32..46`). Companion panels `amd_am4`, `amd_am5`, `amd_umc`, and `AMD_UMC` have zero semantic R8 diffs.

---

## 3. All 15 Verified Legacy Quirks (`SafeHardwareWrite` vs `FaithfulElfReplay`)

| # | Quirk ID | Original ELF Hazard | `SafeHardwareWrite` Resolution |
|---:|---|---|---|
| 1 | `flush_cache_x3d_unchecked_malloc` | `malloc(208,000,000)` without null check | Bounded checked allocation (`flushCacheX3dBounded`) + mockable transport hook |
| 2 | `cpufunctions_amdhk_linux_noop_timer` | 50 ms timer firing into 5-byte no-op slot | Event-driven `triggerAmdHotkey()` API; zero idle timer polling |
| 3 | `cpufunctions_ccx0_double_write` | Writes `CCX0` twice (entry + after `CCX6`) | Single ordered `CCX0..CCX15` commit |
| 4 | `cpufunctions_tabbar_noop_slot` | Connects no-op slot as signal | Explicit `dispatchCpuFunctionsTabRefresh()` |
| 5 | `percore_cppc_dfs_eq_9_bug` | Divides `fid * 25` by `1.25` when `dfs == 9` | Exact AMD BKDG `(fid * 25.0) / (dfs * 0.125)` |
| 6 | `percore_cppc_div_by_zero` | Unchecked `/ did`, `/ nomPerf`, `/ (p0 - 25)` | Explicit `-EINVAL` guards |
| 7 | `clkstretch_untracked_qtimer_leak` | Repeated Start leaks duplicate `QTimer`s | Single tracked state-machine timer (`leakedTimerCount() == 0`) |
| 8 | `slip_linux_dead_load_loop` | `GetCPULoad()` stub always returns `0.0f` | Injected CPU load parameter |
| 9 | `slip_sav_18_vs_19_line_bug` | Saves 19 lines, loads 18 & forces `"Manual"` | Strict 19/20-line validator preserving VID/Manual flag |
| 10 | `xfr_sim_closeevent_leak_xfrloop2` | `closeEvent` disconnects `xfrloop` only | Disconnects both `xfrloop` and `xfrloop2` + disables OC |
| 11 | `amdvf_div_by_zero_did` | Unchecked `/ did` on MSR `0xC0010293` | Returns `-EINVAL` when `did == 0` |
| 12 | `amdvf_closeevent_this_deletelater_bug` | Calls `this->deleteLater()` inside 4 worker loops | Stops and deletes every worker (`leakedWorkerCount == 0`) |
| 13 | `amdvf_nonatomic_threads_left` | Non-atomic `--amd_vf_threads_left` race | `std::atomic<int>` `fetch_sub(1)` |
| 14 | `pm_log_strix_halo_version_not_stored` | Jumps past `[rbx+0xcf0]` version store | Stores `layoutVersion` in `tableVersion` (`versionStoredInCtor = true`) |
| 15 | `mw_prealloc_leak_{bycore,slip,xfr}` | Allocates widget before `check_if_amd()` | Checks AMD platform before allocation (`preallocLeakWitnessed == false`) |

---

## 4. Board Panel Registry Contract (`r84S03Actions()`)

Signature: `octool::core::PanelActionTable octool::core::r84S03Actions();` (by-value return matching `board_panel.cpp::findR8PanelAction`'s `PanelActionTable (*)()`).

Registers **11 actions**:
- `("gpt", "r84-s03-strix-halo-pm", editable=false)`
- `("global", "r84-s03-cpufunctions-perfbias", editable=true)`
- `("global", "r84-s03-cpufunctions-mailbox", editable=true)`
- `("global", "r84-s03-cpufunctions-smbus", editable=true)`
- `("global", "r84-s03-cpufunctions-hotkey", editable=true)`
- `("global", "r84-s03-percore-cppc", editable=true)`
- `("global", "r84-s03-clkstretch", editable=false)`
- `("global", "r84-s03-slip", editable=true)`
- `("global", "r84-s03-bycore", editable=true)`
- `("global", "r84-s03-xfr-sim", editable=true)`
- `("global", "r84-s03-amdvf", editable=true)`

---

## 5. Verification Status

- **MSVC 19.44 (`/W4 /WX`, `/FIgui/tests/test_assertions.h`, linked against `.tmp-codex/core-r8/octool_core.lib`)**: **PASS** (`0` warnings, `0` errors; `6/6` scenario groups passed via `run_no_popup.py`).
- **Clang 23.1.7 (`-std=c++11 -O2 -Wall -Wextra -Werror -UNDEBUG -static -pthread`, linked against `.tmp-codex/core-r8-clang/liboctool_core.a`)**: **PASS** (`0` warnings, `0` errors; PE import audit confirmed `0` dynamic `libunwind`/`libc++`/`libwinpthread` imports; `6/6` scenario groups passed via `run_no_popup.py`).
- **Mutation verification**: Verified on isolated `.tmp-codex/dev-r84-s03/mutation/` copies that breaking Strix Halo PM offset alignment, `amd_am3` 32-entry throttle cap, ASUS DRAM voltage clamp, `percore_cppc` `dfs == 9` divisor, or `amdvf` worker teardown each causes `r84_s03_core_test.exe` to fail immediately, while the intact tree passes cleanly.
- **Linux Qt5 GUI / CLI / live Strix Halo & TR5 hardware tests**: 未运行，等 CI / Linux 实机验证 (`same_boot_verified = false`, `physical_unit_verified = false`, `empirical_model_unverified = true`).

# OCTool R8.3c Intel Platforms Partial-Gaps Implementation Reference

This document records the durable architecture, hardware wire contracts, original Linux ELF quirks, dual-mode safety boundaries, and offline verification coverage for all **117** Intel partial gaps from [r7-coverage.json](validation/r7-coverage.json) and [r8-linux-gaps.md](validation/r8-linux-gaps.md):

- **W790 (1 partial):** `w790_mb/pushButton`
- **W890 (11 partials):** `w890_mb/lineEdit_{6,7,8,10,11}`, `w890_mb/{d1_5,d1_6,pushButton_7}`, `w890_mb/pushButton`, `w890_mb/pushButton_2`, `w890_mb/pushButton_3`
- **Z790 (105 partials):**
  - 78 `intel_memtime/timings_adl/{0..8,10..35,66..108}` (complete 109-row MMIO table)
  - 2 `adl_timings/{numeric-editor,windows-report}`
  - 14 `intel_ctl/pushButton`..`intel_ctl/pushButton_14`
  - 11 `intel_ctl/domain_2/{0,1,2,3,4,11,12,13,14,15,16}` (complete 29-case `domain_2` dispatch table)

---

## 1. Source Files & Modular Integration Contract

| File | Role |
|---|---|
| [r8_intel_gaps.h](../gui/core/r8_intel_gaps.h) | Strict C++11, zero-Qt, zero-OS public declarations, 117-item partial catalog (`r8IntelPartialCatalog()`), `R8IntelExecutionMode`, and `PanelActionTable r8IntelGapsActions()`. |
| [r8_intel_gaps.cpp](../gui/core/r8_intel_gaps.cpp) | Dual-mode (`FaithfulElfReplay` vs `SafeHardwareWrite`) implementation built strictly over `R8LowLevelBus`, `R8EcTransport`, `R8EcArbitrationGuard`, and `R8SmbusI2cTransport` ([r8_hw_transport.h](../gui/core/r8_hw_transport.h)), plus offline capture decoders registered via [board_panel_registry.h](../gui/core/board_panel_registry.h). |
| [r8_intel_gaps_core_test.cpp](../gui/tests/r8_intel_gaps_core_test.cpp) | Self-contained offline unit test suite verifying **117/117** partial IDs across normal, failure, abort, clamp, wrap, replay, and safe modes, including byte-for-byte SHA-256 parity of the 109-row `timings_adl` output. |

### 1.1 Hub Registration Signature (`board_panel_registry.h`)

```cpp
namespace octool { namespace core {
PanelActionTable r8IntelGapsActions();
} }
```

Matches `gui/core/board_panel.cpp::findR8PanelAction`'s `using RegistryFn = PanelActionTable (*)();` directly by value and exposes 7 offline JSON capture actions under existing board tags (`w790`, `w890`, `z790`):

| Board | Action | Editable | Coverage |
|---|---|---:|---|
| `w790` | `r8-mb-first-apply` | `true` | 8-rail First Apply edits, `0x22:{1,2,3}` polarity-flip hazard detection, replay vs safe rejection |
| `w890` | `r8-mb-ec-edits` | `true` | 5 swapped direct EC edits (`0x22:{2,1}`, `0x20:{3,2,1}`), `lineEdit_10`/`11` wrap-hazard detection |
| `w890` | `r8-mb-hidden-clock` | `false` | Hidden/no-op state for `d1_5`, `d1_6`, `pushButton_7` |
| `w890` | `r8-mb-dis-ocp` | `false` | `vrm192c@0xa0` 21-step replay vs 22-step safe `disoc`/`disoc2` sequence |
| `z790` | `r8-timings-adl-report` | `false` | Complete 109-row `timings_adl` report formatter (`setw(50)`, 93-`=` separators) |
| `z790` | `r8-adl-timings-windows-report` | `false` | 41 dead names proof + explicit archived Windows PE boundary (`windowsPeFormatterVerified = false`) |
| `z790` | `r8-intel-ctl-domain2` | `true` | 29-way `domain_2` dispatch metadata, `lineEdit_75` visibility (case 5 only), dialog skip on case 5 |

---

## 2. Dual-Mode Safety Contract (`FaithfulElfReplay` vs `SafeHardwareWrite`)

Every original Linux ELF defect identified against `octool-linux/octool` is preserved explicitly under `R8IntelExecutionMode::FaithfulElfReplay` for offline parity verification and remediated under `R8IntelExecutionMode::SafeHardwareWrite` for live hardware safety:

| Defect / Hazard (Verified Raw ELF) | `FaithfulElfReplay` | `SafeHardwareWrite` |
|---|---|---|
| **W790 `refresh()` short `<4B` block read before `startec()`** | Aborts after 3 EC reads (`abortedAtReadIndex=3`), skips `startEc()` (`ecGateLeaked=true`), `labelsUpdated=0`, `clocksUpdated=false` | `R8EcArbitrationGuard` guarantees `startEc()` always runs (`ecGateLeaked=false` unless `startEc()` itself fails, surfaced in `resumeError`), returns `-EIO`, `labelsUpdated=0` |
| **W790 `MC_VCCD` (`vrm1310`) ramp (`0xa4e64b..0xa4e679`, `0xa4e980..0xa4e993`)** | Un-clamped open-loop `+/-10 mV` steps (overshoots/undershoots by up to `9 mV` when `|target-cur| % 10 != 0`, e.g., `1100 -> 1105` writes `1110`) | Clamps final ramp step to exact `target` (`1100 -> 1105` writes `1105`) and enforces safe `1100..1800 mV` range |
| **W790 EC SMBus `0x22:{1,2,3}` unclamped polarity flip (`>=2100/2330/2300 mV`)** | Emits wrapped byte (`0x80` -> base mV) with `polarityFlipHazard=true` | Pre-validates all 8 edits before any bus write; rejects `>=2100/2330/2300 mV` or non-numeric input with `-EINVAL` (0 bus writes) |
| **W890 `lineEdit_10 <= 2020` / `lineEdit_11 <= 520` 7-bit wrap hazard** | Emits wrapped sign-magnitude byte (`0 -> 0xca=2560 mV` / `0xb4=1280 mV`) with `wrapHazard=true` | Pre-validates all 11 edits before any bus write; rejects `u < 2030` (`lineEdit_10`) or `u < 530` (`lineEdit_11`) with `-EINVAL` (0 bus writes) |
| **W890 `pushButton_3` (`vrm192c::disoc2`) omits Page 1 `0x46 <- 0xff`** | Exact 21-step wire trace (`disoc` 11 steps w/ `0x46`, `disoc2` 10 steps without `0x46`) | RAII `R8EcArbitrationGuard` per phase + optional `safeCoverPage1Reg46=true` (22 steps covering Page 1 `0x46 <- 0xff`) |
| **Z790 `timings_adl` Row 10 `tRTP` reads `0xe004[26:19]` (`tRCD`)** | Reads `0xe004[26:19]` (`trtpLegacyBugActive=true`) for exact SHA-256 parity | Reads corrected `0xe000[19:13]` (`tRDPRE`), preserving legacy alias in `trtpLegacyAliasValue` |
| **Z790 `timings_adl` scrollbar restore quirk** | Restores only vertical scrollbar (`restoredScrollH=0`) | Restores both vertical and horizontal scroll positions |
| **Z790 `adl_timings` `CMD Rate` `ebx` vs `r14` bug (`0x6c781b`)** | Compares `channelSlot == 4` (impossible for `0..3`), writes raw un-decremented `val` (`cmdRateBugReproduced=true`) | Validates `val in {1,2,3}` and writes `val - 1` (`cmdRateBugFixed=true`) |
| **Z790 `setval_tomem2` (`0x242190`) omits bit-31 poll after `0x8000001f` writes** | Polls bit 31 clear (cap 100) only after `0x8000001e` reads; no trailing poll after `0x8000001f` writes | Bounded bit-31 poll after both `0x8000001e` reads and `0x8000001f` writes (`-ETIMEDOUT` on hang) |
| **Z790 `intel_ctl/domain_2/2` (`TAU`) writes `MSR 0x610 edx[23:17]` (PL2 window)** | RMWs `edx[23:17]` (`tauPl2WindowBugReproduced=true`) | RMWs `eax[23:17]` PL1 time window (`tauPl1WindowFixed=true`) |
| **Z790 `intel_ctl/pushButton_12` `profile.pro` `row12[1]` missing `<< 16` (`0x8770d1`) & `rows > 9` guard** | Reproduces `lo16 \| hi16` and passes `10..15` rows before failing `-ERANGE` on `.at(row)` | Requires `>= 16` valid rows before any MSR write (0 writes on truncation) and computes `lo16 \| (hi16 << 16)` |

---

## 3. Platform Implementation Details

### 3.1 W790 (`w790_mb/pushButton` — 1 Partial)

- **8-Rail Sequential Commit Order (`0xa4e390`):**
  1. `lineEdit` (`VCore_1.8V_In`): `vrm152c` @ `0xbe` Page 0 (`base=500, step=10`, block reg `0xcd`)
  2. `lineEdit_2` (`FIVRA_1.8V_In`): `vrm152c` @ `0xbe` Page 1 (`base=500, step=10`, block reg `0xcd`)
  3. `lineEdit_3` (`FAON_1.0v_In`): `vrm1528` @ `0xbc` Page 0 (`base=250, step=5`, block reg `0xcd`)
  4. `lineEdit_4` (`EHV_1.8v_In`): `vrm1528` @ `0xbc` Page 1 (`base=500, step=10`, block reg `0xcd`)
  5. `lineEdit_5` (`MC_VCCD`): `vrm1310` @ `0xc4` Page `0x20` word `0x4c`, open-loop `+/-10 mV` ramp
  6. `lineEdit_6` (`PCH_V082`): EC SMBus `0x22:0x01`, base `820 mV` (polarity flip `>= 2100 mV`)
  7. `lineEdit_7` (`PCH_V105`): EC SMBus `0x22:0x02`, base `1050 mV` (polarity flip `>= 2330 mV`)
  8. `lineEdit_8` (`VNN Main`): EC SMBus `0x22:0x03`, base `1020 mV` (polarity flip `>= 2300 mV`)
- **Edit-Box Residue:** `W790FirstApplyState` preserves non-empty edit text across clicks (original ELF never clears `QLineEdit`s) and reports re-applied boxes in `residueReappliedControls`.
- **Independent `refresh()` (`0xa4d5a0`):**
  - **Phase 1 (EC-first hardware read order):** Reads 3 EC rails FIRST (`0x22:0x01`, `0x22:0x02`, `0x22:0x03`), THEN 5 VRM voltages (`0xbe` p0/p1, `0xbc` p0/p1, `0xc4` p`0x20`), 4 load-lines, and 4 OCPs.
  - **Phase 2 (Clocks):** Reads `rd_cg_bclk_fd1` (`0xd2:0xf0` -> `d1_5`) and `rd_cg_bclk_fd0` (`0xd2:0xe0` -> `d1_6`).
  - **Phase 3 (16 interleaved labels):** `label_8..12` (5 voltages), `label_24/25` (VCore/FIVRA LL), `label_26/27` (VCore/FIVRA OCP), `label_44/45` (FAON/EHV LL), `label_46/47` (FAON/EHV OCP), `label_13/14/16` (3 EC rails).

### 3.2 W890 (`w890_mb` — 11 Partials)

- **5 Direct EC Edits (`w890_mb/lineEdit_{6,7,8,10,11}`):** Swapped SMBus map vs W790 (`PCH_V082=0x22:0x02` max `1800`, `PCH_V105=0x22:0x01` max `1800`, `VNN Main=0x20:0x03` max `1800`, `CPU 3.3V=0x20:0x02` max `4200` / wrap `<=2020`, `PCH_V18A=0x20:0x01` max `2800` / wrap `<=520`). Verified `Ui_w890_mb` (`sizeof=0x298`) offsets: `lineEdit_6:+0x90`, `lineEdit_7:+0x98`, `lineEdit_8:+0x78`, `lineEdit_10:+0x80`, `lineEdit_11:+0x88`.
- **3 Hidden Clock Controls (`w890_mb/{d1_5,d1_6,pushButton_7}`):** Hidden unconditionally in `w890_mb::C2` (`d1_5:+0x220`, `d1_6:+0x00`, `pushButton_7:+0x208`), untouched by `refresh()`, and `on_pushButton_7_clicked` (`0xa5ff10`) is a 5-byte `endbr64; ret` zero-side-effect no-op.
- **Primary Apply (`w890_mb/pushButton`, `0xa5ff40`):** 11-rail sequential commit (`lineEdit, _2, _3, _4, _5, _9` across `vrm192c@0xa0` + `vrm1929@{0xa4/0xb0, 0xa8/0xb4, 0xac}`, followed by the 5 EC rails), unconditional `"Applied!"`, and EC-first (`0x22:1` before `0x22:2` -> `0x20:{3,2,1}`) 19-label interleaved `refresh()` (`0xa5f290`, 0 clock reads).
- **Secondary Apply (`w890_mb/pushButton_2`, `0xa60be0`):** Exact interleaved 8-field LL/OCP order: `lineEdit_12`, `lineEdit_13`, `lineEdit_14`, `lineEdit_15`, `lineEdit_20`, `lineEdit_21`, `lineEdit_22`, `lineEdit_23` (`+0x268..+0x280`, `+0x1e8..+0x200`).
- **Dis OCP (`w890_mb/pushButton_3`, `0xa5ff30`):** Targets ONLY `[this+0x30]` (`vrm192c@0xa0`), zero dialog, zero `refresh()`. Exact 21-step wire sequence (`disoc` Page 0 writes `0x46 <- 0xff`; `disoc2` Page 1 omits `0x46`; optional 22nd step in `SafeHardwareWrite`).

### 3.3 Z790 `intel_memtime::timings_adl` (78 Partials / 109 Total Rows)

- **MCHBAR & Bank Probe:** PCI probe `0x8086:{0x4660,0x4668,0x4648}` -> `00:00.0` reg `0x48 - 1` (masked `& ~1` in `SafeHardwareWrite`); 16-slot MC0 RTL probe selects Bank 0 (`bankDelta=0`, `110` MMIO reads) or falls back to Bank 1 (`bankDelta=0x10000`, `125` MMIO reads).
- **Special Rows:** Row 2 `tRCD WR` (`0xfedce000[31:24]`, fallback `0xfedde000` on `0xff`, adding `+1` MMIO read -> `111`/`126`); Row 5 `CMD Rate` (`0xe088[4:3] + 1`); Row 10 `tRTP` (`0xe004[26:19]` legacy bug vs `0xe000[19:13]` corrected); Row 75 `TT_idle_counter` (`0xe044[0:0]` strictly 1-bit); Rows `77..108` fixed RTL offsets (never add `bankDelta`).
- **Formatting & Verified Parity:** `std::left << std::setw(50)` + 93-`=` separators between the 7 row groups `{6,8,22,4,26,11,32}` + `\n\n` + DDR5 or DDR4 (`98`-`-` + `"Misc Registers: "`) tail. Unit tests verify all-zero MMIO produces exact `6,246` bytes with SHA-256 `6f8fe415f71c9954001cadb83cdb4b030d307546aade56742a6a6d8c32a8ec37`, matching the recorded original Linux ELF run in [r5-z790-a-rea.json](validation/r5-z790-a-rea.json).

### 3.4 Z790 `adl_timings` (2 Partials: `numeric-editor`, `windows-report`)

- **Dead 41 Stored Names Proof:** `z790AdlTimingsDescriptors()` has 44 descriptors (`0..43`), while `z790AdlTimingsDeadStoredNames()` has 41 strings (omitting ordinals `33, 34, 35`: `tRPab_ext`, `tPPD`, `trefsbrd`). The 41-string vector has 0 read references in Linux ELF; `on_pushButton_clicked` indexes `descriptors` directly with 1:1 ordinal alignment (`channel_targets` at `this+0x60`, `is_arl` at `+0xe8`, `ui` at `+0xf8`).
- **`setval_tomem2` & `mem_profile.sav`:** Loops SAGV `1..N-1, 0` and appends an extra `target=0, sagv=0` broadcast RMW for non-RTL indices (`idx != 13 && idx != 14`), never for RTL rows `36..43`. Full CSV Save/Load round-trip implemented.
- **Explicit Windows PE Boundary (`adl_timings/windows-report`):** `Tool.exe` is absent from this workspace. `z790AdlTimingsWindowsBoundary()` strictly enforces `edition="linux-elf-verified"`, `windowsPeFormatterVerified=false`, `toolExePresent=false`, recording archived PE metadata (`refresh=0x50cf70`, `publish=0x50d2e8`, `comboSlot=0x50be00` from [r7-z790-c-rea.json](validation/r7-z790-c-rea.json) and [r7-z790-inventory.json](validation/r7-z790-inventory.json)) without fabricating PE runtime claims.

### 3.5 Z790 `intel_ctl` (14 Buttons + 29 `domain_2` Cases incl. 11 Partials)

- **All 14 Buttons (`PushButton1`..`PushButton14`):** `Apply Voltage` (6-vs-10 FIVR domains, exact IEEE-754 divisor `0.9766129` from `0x1643450`), `Apply Ratios`, 13-step `Maxout All Limits`, 29-way `Write`, `Apply Core`, `Apply Ring` (MAXIMUS+RKL `EC[0,0xe7]` VCore safety bump `1750/1850 mV` & restore), `Apply BCLK` (OCMB `0x22/0x23` vs `0xd2` `0.1 MHz / 10 ms` ramp + MAXIMUS `fd1`), Per-Core Matrix (`7-arg` `2000 us` vs `6-arg`, desktop double-write, NVL/GNR-SP status `0x04`/`0x12` retry), `XOC` (`adl_xoc` with `WA_QuitOnClose`/`WA_DeleteOnClose`), `Toggle Dynamic Mem` (`MCHBAR+0x5da0=1/4`, `0x5da4=0x80000122`), 16-row `profile.pro` Save/Load (pre-drop to `35`, unconditional `Wr1AE`, `row12[1]<<16` bug vs fix, `Wr_octvb_vec2` 3x with `<=115` clamp), `Synch All Overrides` (0 HW writes), `Loop Boost Curve` (`50000000000/n` primer sweep with clean close/stop exit).
- **All 29 `domain_2` Cases (`0..28`):** Covers all 11 partial items (`0 PL1`, `1 PL2`, `2 TAU`, `3 ICCMAX`, `4 ICCMAX Unlimit`, `11 OS Max Ratio`, `12 HWP Min Ratio`, `13 HWP Max Ratio`, `14 BCLK Aware`, `15 Disable Ring DownBin`, `16 Disable TVB Clipping` inverted polarity), Case `5` (`OCMB Final VF Ratio` showing `lineEdit_75` and skipping `"Applied!"`), Case `17` (`Disable TVB V Opt` Dual-SET AND Dual-CLEAR of bits 3 & 4), and extended Linux ELF cases `19..28` (`FIVR Spread` `0x5a08`, `FIVR FSW` `0x5a18`, `IVR Faults Dis`, `IVR Eff Dis`, `MSR 0x1fc` bits `18,19,20,24,25`, `HW_Guide_Sch` `MSR 0x17d1` bit 0).

---

## 4. Verification Status & Boundaries

- **Verified offline (MSVC 19.44 `/W4 /WX /FI test_assertions.h` & Clang 23.1.7 `-std=c++11 -Wall -Wextra -Werror -UNDEBUG -static`):**
  - `r8_intel_gaps_core_test`: **117/117** Intel partial IDs verified PASS (`W790 1/1`, `W890 11/11`, `Z790 105/105`) across normal, replay, safe-clamp, wrap-hazard, EC-leak/RAII, timeout, truncation, and offline capture decode paths.
  - Zero dynamic `llvm-mingw` DLL dependencies (`libunwind.dll`/`libc++.dll`/`libwinpthread-1.dll`) verified via PE import audit.
- **Not run locally (pending Wave Integrator / Linux CI / Hardware):**
  - CMake/qmake hub integration (`r8_core_sources.cmake`, `r8_core_tests.cmake`, `r8_gui.pri`, `board_panel.cpp`), Linux Ubuntu 24.04 ASan+UBSan CI, and physical W790/W890/Z790 hardware validation.
  - Windows PE (`Tool.exe`) runtime formatting bodies remain explicitly unverified (`windowsPeVerified = false`).

# R8.4-S04a Intel Controls Core (`intel_ctl2/3/5/6`, `nova_lake_cpu`, `OCTVB_NVL`, Sub-Widgets)

This document records the durable C++11 core architecture, raw-ELF-verified hardware protocol contracts, dual-mode hazard remediations (`SafeHardwareWrite` vs `FaithfulElfReplay`), binary/CSV profile formats, and verification evidence for Slice **R8.4-S04a** (Groups A, B, and C of `R8.4-S04`).

## 1. Scope & Disjoint File Ownership

Slice `R8.4-S04a` implements the Qt-free, OS-free strict C++11 core logic and mockable hardware backends for 16 Qt5 classes + 2 companion non-Qt classes (`nova_lake_cpu`, `OCTVB_NVL`, plus `OCTVB_ARL`) + shared hardware helpers:

- **Core Header:** [r84_s04a_intel_ctl.h](../gui/core/r84_s04a_intel_ctl.h)
- **Core Implementation:** [r84_s04a_intel_ctl.cpp](../gui/core/r84_s04a_intel_ctl.cpp)
- **Unit & Mutation Test Suite:** [r84_s04a_core_test.cpp](../gui/tests/r84_s04a_core_test.cpp)
- **Interface Contracts:** [board_panel_registry.h](../gui/core/board_panel_registry.h) and [r8_hw_transport.h](../gui/core/r8_hw_transport.h)
- **Related Prior Evidence:** [legacy-nvl-profile.md](legacy-nvl-profile.md) and [legacy-intel-ngu.md](legacy-intel-ngu.md)

### Covered Classes

| Group | Classes | Target Platform / Role |
|---|---|---|
| **A (Sub-Widgets)** | `intel_ctl_left` (`0x38`, 91 widgets), `intel_ctl_left2` (`0x38`, 157 widgets), `gnr_vidtable` (`0xe8`), `specific_core_widget` (`0xc8`) | Pure state / UI projection models (0 hardware I/O) |
| **B (Nova Lake)** | `intel_ctl6` (`0x310`, **10 R8 diffs**), `intel_ctl6_Working_Thread`, `intel_ctl6_Working_Thread2`, `nova_lake_cpu` (10 methods), `OCTVB_NVL` | Nova Lake primary controls, external `clkgen_9595`, `MB_SMB` fallback, `0x18f2` binary `.pro` |
| **C (Legacy/ARL/GNR-SP)** | `intel_ctl2` (`0x3c0`), `intel_ctl3` (`0x4e8`, `OCTVB_ARL`), `intel_ctl5` (`0x3f8`, 180 GNR-SP settings, `0x7aa` binary `.pro`) + 6 `Working_Thread`/`Working_Thread2` workers | ADL/RPL >24C & HEDT, Arrow Lake, Granite Rapids-SP |

---

## 2. MainWindow Entry Dispatch (`on_actionControls_triggered` @ `0x90d450`)

`resolveControlsLaunch()` implements the exact 7-step branch order from the R8 Linux ELF:

1. `isAmd == true` -> returns `-ENOTSUP` with `"Error" / "Not Supported!"`.
2. `isNvl == true` (`GLOBAL_IS_NVL`) -> evaluates `ocOk = (!nvlOcLock && nvlOcEnabled && nvlOcOptIn)`:
   - When `!ocOk`, concatenates `"OC Lock! "` (`nvlOcLock`), `"OC Dis! "` (`!nvlOcEnabled`), and `"OC OptIn Dis! "` (`!nvlOcOptIn`) into `"Error"` warning, **and still opens `intel_ctl6` with `restrictedReadOnly = true` (`b = true`)**.
3. `isGnrSp == true` (`GLOBAL_IS_GNR_SP`) -> `intel_ctl5`.
4. `isArl == true` (`IS_ARL_GLOBAL`) -> `intel_ctl3`.
5. `coreCount > 24 && !isAdl` -> `intel_ctl2`.
6. `intelHedtId != -1` (`is_intel_hedt()`) -> `intel_ctl2`.
7. Fallback -> `intel_ctl`.

All launched panels set `quitOnClose = true` (`Qt::WA_QuitOnClose`) and `deleteOnClose = true` (`Qt::WA_DeleteOnClose`).

---

## 3. Transport Architecture & Mockable Seams

All low-level register, MMIO, PCI, EC, SMBus, and VRM traffic flows through `octool::core::R8LowLevelBus`, `R8Clock`, `R8EcTransport`, `R8SmbusI2cTransport`, `R8VrmController`, and overflow-checked `r8MmioRead` / `r8MmioWrite` from [r8_hw_transport.h](../gui/core/r8_hw_transport.h), plus S04a seams:

- **`R8OcmbMailbox`:** Bounded `MSR 0x150` OC Mailbox driver (default cap `kDefaultOcmbMaxPolls = 200`, matching `intel_pm3::pm2_done` `0xc8`; `101` polls for `on_dynamic_clicked`). Supports NVL physical-ID routing `(physId & 0x1fff) << 13`.
- **`R8Clkgen9595`:** Nullable external clock generator interface (`getButtonStep`, `setButtonStep`, `getCpuMhz`, `getPcieMhz`, `applyCpuMhz`, `applyPcieMhz`).
- **`R8PciSysfsController` & `matchPciSysfsIds()`:** Mockable PCI bind/unbind seam for `disable_enable_device(0x8086, 0xd71d)`.
- **`R8DynamicFreqControl`:** Seam for `SET_DYNAMIC_FREQ(1)` / `SET_DYNAMIC_FREQ(2)`.
- **`R8PrimeStressControl`:** Seam for `PRIMEIT::stressit_cmdstop()` in `Working_Thread`.
- **`R8ProfileStore` & `R8PlatformEnv`:** Pure-virtual profile I/O and board/CPU/process discovery seams.

---

## 4. Nova Lake (`intel_ctl6`, `nova_lake_cpu`, `OCTVB_NVL`, Helpers)

### 4.1 All 10 R8 `intel_ctl6` Semantic Diffs Implemented

1. **`init` (`C1`/`D1`, `sizeof 0x308 -> 0x310`):** Probes ASUS EC SMBus `0xd2` first; on miss, falls back to R8 `MB_SMB::readByte(0xd2, 0)` (`[this+0x308]`), sets `hasExtClkgen = true`, initializes `clkgen_9595` `buttonStep = 0.1f` if `0.0f`, and removes the duplicate `PB14` XOC signal connection (`xocConnectCount == 1`).
2. **`onDynamicClicked` (`0x60ff80`):** Calls `SET_DYNAMIC_FREQ(1)` (enable) or `SET_DYNAMIC_FREQ(2)` (disable) -> `delayUs(100000)` (100 ms) -> OCMB `0x8040001e` (enable) / `0x8020001e` (disable) -> bounded 101-poll loop (`initial + 100`) -> 1 trailing `Rdmsr(0x150)`. In `SafeHardwareWrite`, `-ETIMEDOUT` aborts without flipping `dynamicMemOn`.
3. **`refresh` (`0x610110`):** Uses `nova_lake_cpu::getSaPllStatus()` (`MMIO 0x5848`) instead of legacy `get_ngu_freq()`.
4. **`onApplySpecificCores` (`PB8`, `0x61f120`):** Parses secret `"12345"` granular override suffix (`"<base>12345<digit>"` -> `ratioInt = (int)base + 1`, `deltaMhz = (ratioInt - base) * 100.0 + digit * 100.0`) -> `setGranularFrequencyMinus` (`CSWTCH.7390`) + `wrRatio` + Voltage Rule curve.
5. **`onSynchAllP` (`PB5`) & `onSynchAllE` (`synch_alle_clicked`):** Parses fractional `double` ratios (replacing `toUInt`), calling `setGranularFrequencyMinus` when fractional.
6. **`onApplyFabric` & `onApplyVoltage` (`PB1`):** Enforces UFS CCD0/CCD1 ordering, fabric voltage curve `0.43352328 * freq - 327.2098889` clamped `[700, 1150]` mV, and OCMB `0.9766129` mV VID encoding.
7. **`onApplyNpu` (`npu_clicked`, `0x62a700`):** Wraps OCMB `0x80000810`/`0x80000811` with PCI `0x8086:0xd71d` disable/re-enable, remediating Q06 (`esi` clobber + missing post-write poll + guaranteed re-enable on error).
8. **`onSaveProfile` / `onLoadProfile` (`PB11`/`PB12`, `0x62d720`):** Explicit little-endian `0x18f2`-byte (6386B) binary `.pro` codec applying per-core `wrRatio`, `OCTVB_NVL::setTrl` + `setPercore`, NGU at `+0x1637`, CCD0/1 TRLs, and `Wr199`.
9. **`onWaterPreset` (`water_preset_clicked`, `0x61d1d0`):** Supports `"698"` (`baseSp = 128`) and `"696"/"674"/"676"/"678"` (`baseSp = 116`), 2C/4C/All-C targets & voltage curves, and `MSR 0x610` 600W (`0x258`) PL1/PL2.
10. **Full Companion Slots:** `onApplyRatioLimits` (`PB2`), `onMaxoutAllLimits` (`PB3`), `onWriteSetting` (`PB4`, 45 settings including 16 `POWER_CTL_*` `MSR 0x1fc` and 10 `VR_MISC_CONFIG_*` `MSR 0x603`), `onApplyRing` (`PB6`), `onApplyBclk` (`PB7`), `onAddBinModules`, `onLoopBoostCurve` (`PB13`), `onApplyNgu`, `onApplyGt`, `onXocClicked`, `buildVidTable`.

### 4.2 `nova_lake_cpu` (10 Verified Methods) & Shared Helpers

| Routine | Offset / MSR / Formula |
|---|---|
| `init` (`C1`) | PCI `00:00.0` `0x48`/`0x4c` MCHBAR (`& ~1` Safe vs `- 1` Replay), PCI `0x8086:0x461d` probe, OCMB `0x80000005` & `0x80000205` |
| `getSaPerfStatus` | 64-bit MMIO `mchbar + 0x5918` |
| `getIpuRatio` | `(saPerfStatus >> 27) & 0xff` |
| `getSavVid` | `step = (v & 0x100) ? 10 : 5`; `0` if `(v & 0xff) == 0`; else `(((v >> 9) & 0xff) + (v & 0xff)) * step` |
| `getSaPllStatus` | 64-bit MMIO `mchbar + 0x5848` |
| `bandgapBypass` | Swaps base to REGBAR `0xfe000000`, reads 32-bit `0x1f64`, unconditionally restores `mchbarBase`, returns `(v >> 1) & 1` |
| `getMemssQclkRatio` | `Rd_MMIO32(mchbar + 0x12908) & 0xff` |
| `getGeardown` | `Rd_MMIO32(mchbar + 0xe088) & 1` |
| `getDllBwCb` | `Rd_MMIO32(mchbar + 0x2804)`: `bw=(v>>23)&0xf`, `cb1=(v>>27)&3`, `cb2=(v>>21)&3` |
| `getLvrTarget` | Table `{(1,1),(4,5),(3,5),(2,5)}` for `idx=0..3`; `v = ((uint64_t)base * raw + 0x100) >> 9`; `(v * num + (denom >> 1)) / denom`; rejects `idx >= 4` (`-EINVAL`, Q13) |
| `rdCorePllRatioVoltageNew` | `MSR 0x196`: `freq = (eax & 0xffff) * 16.67`, `vid = (int)((eax >> 16) * 2.5)` |
| `setGranularFrequencyMinus` | `CSWTCH.7390` `{50.0, 33.33, 25.0, 100.0, 16.67}` for step codes `2..6` (else `100.0`), half-up `100*(q-n) >= 50.0` |
| `OCTVB_NVL` | `0x80000024/25` (per-core, `(physId & 0x1fff)<<13`), `0x84000024/25` (P-TRL), `0x84200024/25` (E-TRL); `bit28` Point 1; clamps `<= 100 C` (Pt0) / `<= 105 C` (Pt1) |
| `OCTVB_ARL` | `0x80000024/0x80001024` & `0x80000025/0x80001025` (per-core, `(id & 0xff)<<16`, bit 12 Pt1); `0x80000124/0x80001124` & `0x80000125/0x80001125` (TRL, `(idx & 0xff)<<16`, bit 12 Pt1) |
| `NVL_MEM_CFG` UFS & TRL | `set_ufs_min_max_ratio` (`0x24d580`): per-CCD `MSR 0x620` RMW on CCD representative CPU; `Set_OcTurboRatioLimits` (`0x24d810`): OCMB `0x8000002b \| (isEcore<<26) \| ((cu&7)<<21) \| ((slot&7)<<8) \| ((slot==7)<<28)`, `eax = ratio \| (count<<8)` |

---

## 5. Dual-Mode Hazard Remediation Register (`R84S04aMode`)

Default mode is **`R84S04aMode::SafeHardwareWrite`**. `FaithfulElfReplay` witnesses legacy ELF defects cleanly without inducing UB, NULL dereferences, or stack buffer overflows.

| ID | Affected Routine | Legacy ELF Hazard | `SafeHardwareWrite` (Default) | `FaithfulElfReplay` |
|---|---|---|---|---|
| **Q03** | `intel_ctl6::onApplyBclk` (`PB7`) | Non-zero PCIe BCLK when `hasExtClkgen==0` (`clkgen_9595* == nullptr`) causes NULL-deref SIGSEGV | Rejects with `-ENODEV` (`clkgen == nullptr` guarded) | Witnesses `Q03`, returns `-EFAULT` safely (no crash) |
| **Q05** | `intel_ctl3::onApplyMemss` (`PB16`) & `PB12` | OCMB `0x610`/`0x611` (and `0x411..0x811`) missing bit 31 `RUN_BUSY` (`0x80000000`) | Sets bit 31 (`0x80000610`/`0x80000611`, `0x80000411..0x80000811`) | Emits raw `0x610`/`0x611` & logs `Q05` |
| **Q06** | `intel_ctl6::onApplyNpu` + `matchPciSysfsIds` | Unbounded `0x80000810` spin, zero post-write poll on `0x80000811`, `device == vid` clobber | Proper `0x8086:0xd71d` match, bounded poll on GET & SET, re-enable on error | Reproduces mismatch & no-poll (`Q06`) |
| **Q07** | `intel_ctl6::onApplyRing` (`PB6`) | Uninitialized stack `eax` on GET `0x80000210` & unconditional CCD1 write | Zero `eax=0`; guards CCD1 `MSR 0x620` write on `ccdCount > 1` | Sentinel `0xdeadbeef`; writes CCD1 (`Q07`) |
| **Q10** | `setNguRatio` | Missing `< 0` clamp (negative wrap); ARL/NVL `RW_MMIO::Wr_MMIO` omits `mchbarBase` | Clamps `[0, 255]`; full `mchbarBase + 0x5da0/0x5da4` via `r8MmioWrite` | Upper clamp only; raw `0x5da0/0x5da4` (`Q10`) |
| **Q11** | All OCMB `MSR 0x150` loops | Unbounded infinite busy-spin on bit 31 | Finite poll bound (`200` default, `101` dynamic) returning `-ETIMEDOUT` | Bounded (never hangs test harness) |
| **Q12** | `setGranularFrequencyMinus` | No post-write poll / status check after `0x80000027` | Bounded post-write poll + non-zero statusByte `-EIO` check | Fire-and-forget write (`q12NoPollWitnessed`) |
| **Q13** | `NovaLakeCpu::getLvrTarget` | Missing `idx < 4` check -> OOB stack read | Rejects `idx >= 4` with `-EINVAL` | Rejects `-EINVAL` & sets `q13OobWitnessed` |
| **Q14** | `intel_ctl3` domain combo | Literal `"7 NUG"` typo | Canonical `"7 NGU"` | Preserves literal `"7 NUG"` |
| **Q16** | `Working_Thread2` (all 4 ctls) | Windows `StressAVX512Win.exe` stripped to silent Linux no-op | Explicit `-ENOTSUP` (`notSupportedOnLinux = true`) | `linuxNoOpStub = true`, returns `0` |
| **Q17** | `intel_ctl6::PB8` `"12345"` suffix | Unvalidated secret suffix parsing | Strict `'0'..'9'` digit & finite `base >= 0` validation | Verbatim Qt `toDouble`/`toInt` |
| **Q18** | `intel_ctl5` (`0x7aa`) & `intel_ctl6` (`0x18f2`) `.pro` load | Only checked `size > 0x7a9` / `> 0x18f1`, reading arbitrary oversized file onto fixed stack buffer (**stack buffer overflow**) | Enforces **exact** `== 0x7aa` (1962B) / `== 0x18f2` (6386B), explicit LE field decoding, 0 HW writes on rejection | Returns `-EOVERFLOW` (`wouldOverflowStack = true`), never overflows memory |

---

## 6. Group C Highlights (`intel_ctl2`, `intel_ctl3`, `intel_ctl5`)

- **`intel_ctl2`:** Supports 6 standard vs 10 FIVR voltage domains, 29 `domain_2` settings, MAXIMUS+RKL manual VCore bump (`0x6d6`/`0x73a` mV) around Ring apply, and strict 16-row CSV `.pro` serialization/parsing.
- **`intel_ctl3` (Arrow Lake):** Implements 10 ARL domains, 7-domain `onApplyVLimits`, Q05-fixed `onApplyMemss` (`PB16`), Q10-fixed `onApplyNgu` (`PB17`), 22-row ARL CSV `.pro` codec with per-core granular minus and `OCTVB_ARL`, and `PB20` 9-byte no-op.
- **`intel_ctl5` (Granite Rapids-SP):** Exposes the complete **180-entry** GNR-SP `domain_2` catalog extracted verbatim from `intel_ctl5::C1` (`0x5f5aeb..0x5f6daf`, covering MSR, OCMB, 64-bit TPMI MMIO, and 32-bit PCI config writes), `"698"/"696"`-only Water Preset, `gnr_xoc` launch with `xoc_set -> refresh`, and exact `0x7aa`-byte (1962B) binary `.pro` codec with Q18 guard.

---

## 7. Registry Export (`r84S04aActions()`)

`octool::core::r84S04aActions()` returns `PanelActionTable` **by value** (matching `board_panel.cpp::findR8PanelAction`'s `using RegistryFn = PanelActionTable (*)();`) with 8 fail-closed offline capture actions mapped directly onto `board_panel.cpp`-reachable board selectors (`global`, `arl`, `nvl`), enforcing Intel `pciVendor == 0x8086`, strict override key whitelisting, and strict edit-string validation:

1. `("global", "intel_ctl2", editable=true)`
2. `("arl", "intel_ctl3", editable=true)`
3. `("global", "intel_ctl5", editable=true)`
4. `("nvl", "intel_ctl6", editable=true)`
5. `("global", "intel_ctl_left", editable=false)`
6. `("global", "intel_ctl_left2", editable=false)`
7. `("global", "gnr_vidtable", editable=false)`
8. `("global", "specific_core_widget", editable=true)`

---

## 8. Verification & Mutation Evidence

All Windows test builds and binaries are isolated under `.tmp-codex\dev-r84-s04a\` and executed through `.tmp-codex\vm-probe\run_no_popup.py` (`SetErrorMode` zero-popup policy):

- **MSVC 19.44** (`/O2 /MT /EHsc /W4 /WX /utf-8 /FItest_assertions.h`): **0 warnings, 0 errors — PASS (8/8 scenario groups)**.
- **Clang 23.1.7** (`-std=c++11 -O2 -Wall -Wextra -Werror -UNDEBUG -static -pthread`): **0 warnings, 0 errors — PASS (8/8 scenario groups)**; bonus `-Wconversion -Werror`: **0 warnings**.
- **Static PE Import Audit:** Zero dynamic llvm-mingw DLLs (`libunwind.dll`, `libc++.dll`, `libwinpthread-1.dll` absent; only `KERNEL32.dll` + Windows UCRT `api-ms-win-crt-*.dll`).
- **Live Mutation Verification (7/7 Mutants Killed):** Breaking each of Q18 (`0x18f2` & `0x7aa` oversized `.pro`), Q03 (`clkgen_9595 == nullptr`), Q05 (`RUN_BUSY` bit 31), Q13 (`GetLvrTarget` `idx >= 4`), Q10 (`set_ngu_ratio` `< 0` clamp), and Q11 (OCMB `-ETIMEDOUT`) individually causes `r84_s04a_core_test.exe` to fail loudly with assertion abort; intact tree passes 100%.

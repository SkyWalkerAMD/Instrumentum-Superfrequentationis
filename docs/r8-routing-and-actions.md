# R8.1 Versioned Linux Board Routing, 8 Changed MainWindow Actions & `actionStress_Mem`

This document records the durable architecture, reverse-engineered evidence, fail-closed product contracts, and verification coverage for **R8.1** (`gui/core/r7_global_route.{h,cpp}` and `gui/core/r8_route_actions.{h,cpp}`).

Related references: [R8 recovery plan](r8-recovery-plan.md), [R8 Linux gap inventory](validation/r8-linux-gaps.md), [legacy menu routing](legacy-menu-routing.md), [legacy UI connections](legacy-ui-connections.md).

---

## 1. Versioned Edition Separation & Non-Regression Baseline

To preserve 100% behavioral parity with all archived R7 routing captures and tests while supporting the updated Linux binary, `octool::core::MenuEdition` separates three explicit editions:

| `MenuEdition` | JSON `"edition"` | Display Label | Source Binary Baseline | Type-2 Out-of-Range String |
|---|---|---|---|---|
| `MenuEdition::LinuxElf` | `"linux"` | `"Linux ELF"` | Archived Old Linux ELF (`44598dc8...aff10`) | `"<BAD INDEX>"` |
| `MenuEdition::LinuxElfR8` | `"linux-r8"` | `"Linux ELF (R8)"` | New Linux ELF (`75c193b7...b5d6`) | `"<BAD INDEX>"` |
| `MenuEdition::WindowsPe` | `"windows"` | `"Windows PE"` | Archived Windows PE (R7 baseline) | `"BAD_INDEX"` |

**Strict Edition Isolation:**
- `MenuEdition::LinuxElf` and `MenuEdition::WindowsPe` retain bit-for-bit identical routing, admission, form counts (`87`/`91`), and output fields for all existing R7 captures (`338` typed routes, `9` decoded menu captures, `14` rejected captures, and all `12` shipped `analysis/fixtures/r7-global-route-*.json` captures).
- R8-only probe keys (`linux_strix_halo`, `nvl_smbus_probe_20`, `raw_vrm_smbus_probe`, `raw_vrm_smbus_addr`, `sysfs_write_permitted`) are strictly rejected with `std::invalid_argument` if supplied under `"linux"` or `"windows"` editions.

---

## 2. Startup Detection & Menu Visibility Deltas

### 2.1 `is_strix_halo()` (`0x228bf0`) & `is_gpt()` (`0x228b80`)
- Implemented via `detectStrixHaloAndGpt(isAmdHost, pciDevices)` in `gui/core/r8_route_actions.cpp`.
- On AMD hosts (`check_if_amd() == true`), `MainWindow::MainWindow` (`0x904e08..0x904e4d`) runs `is_gpt()` (`PCI 1022:1122` or `1022:1507`), calls `set_to_gpt()` if true, and then runs `is_strix_halo()` (`PCI 1022:1507` only, zero CPUID/DMI checks), which also calls `set_to_gpt()`.
- **Documented original quirk:** When `PCI 1022:1507` is present on an AMD host, both `GLOBAL_IS_GPT` and `GLOBAL_IS_STRIX_HALO` become `true` and `set_to_gpt()` executes twice (`setToGptCalls == 2`). On Intel hosts (`!isAmdHost`), neither predicate runs even if a spoofed `1022:1507` entry exists.

### 2.2 `isit_gnr_sp()` (`0x39b1e0` vs Old `0x390410`)
- Implemented via `detectGnrSpR8(hostBridgeVendor, hostBridgeDevice, pciDevices)` vs `detectGnrSpLegacy(pciDevices)`.
- Old Linux ELF only checked `count(PCI 8086:3258) > 1`.
- New Linux ELF verifies `hostBridgeVendor == 0x8086`, accepts `count(8086:3258) > 1`, and adds a single-socket fallback matching `hostBridgeDevice` in `[0x09a0, 0x09b0]` (inclusive).

### 2.3 `checkvrm()` (`0x44b9e0` vs Old `0x43bc10`)
- Implemented via `evaluateCheckVrmR8(...)`.
- **Strix Halo early gate:** If `GLOBAL_IS_STRIX_HALO` is set, requires `"Pro WS"` in `getmobo()` (otherwise returns `0` immediately); when `"Pro WS"` matches and `is_device_ecsmb(0x42)` succeeds, returns `0x18` (`24`).
- **NVL `0x40` reg `0x99` ID extension:** Recognizes `0x5254`, `0x5452`, and `0x5202` -> **`0x17`** (`23`, `vrm3701(0)` EC-SMB) in addition to `0x2502 -> 0x16` (`vrm2902`) and default `0x15` (`vrm1356`).

### 2.4 Startup Menu Filter (`actionForce_Sensor` at `ui+0x2a0`)
- The 87 QActions (`82` menu-attached, `5` unattached), 64 common filter steps, and AMD/Intel vendor hide lists are unchanged between Old and New Linux ELF.
- Only `actionForce_Sensor` (`menuECMSBUS` pos 35, caption `"Force Sensor"`) changed its board-name filter:
  - **Old Linux (`"linux"`):** Visible only if `getmobo()` contains `"EDITION 20"`.
  - **New Linux (`"linux-r8"`):** Visible only if `getmobo()` contains `"Z990"` AND (`"APEX"` or `"EXTREME"`).
- Vendor hide list audit verified from `MainWindow::MainWindow`: `actionVF_Points` (`+0x48`) and `actionOCTVB` (`+0x108`) are hidden on AMD and reachable on Intel; `actionV_Clamp` (`+0x170`) and `actionStress_Mem` (`+0x258`) are reachable on both AMD and Intel when admitted.

---

## 3. All 8 Changed `MainWindow` Actions + `actionStress_Mem`

| # | Action (`OriginalMenuAction`) | Old VA -> New VA | MetaCall Index | R8.1 Behavioral Summary |
|---|---|---|---:|---|
| 1 | `actionAM5_MB_2` (`AmdBoard`) | `0x8ee5f0` -> `0x90f8a0` | 54 | Rejects non-AMD (`"Not Supported!"`). On AMD (`linux-r8`): checks `linux_strix_halo` **first** (unobserved -> `MissingObservation`, `true` -> `gpt_mb` preempting `WRX90E`/`TRX50`/TR5/Shimada/AYW), else original `board_lookup` (`tr5_mb2` / `tr5_mb`+2 VRM / `am5_mb4` / `am5_mb3`). |
| 2 | `actionADL_MB` (`IntelZBoard`) | `0x8e6550` -> `0x907070` | 44 | On NVL: `"VZEDC"` -> `nvl_mb2` (short-circuits before SMBus/VRM). Else on `linux-r8`: probes `nvl_smbus_probe_20` (`!present` -> `MissingObservation`, `BusError` -> `MenuBoundary::BusFault`, `Hit` -> `nvl_mb3(3)`, `Miss` -> `checkvrm()` where `0x17` -> `nvl_mb3(0)`, else `nvl_mb` + `nvl_tuners`). |
| 3 | `actionVRM` (`RawVrm`) | `0x8e7e70` -> `0x908bf0` | 1 | Adds NVL `valid_address(0x20)` -> `{0xe75x3}` (`vrm3701(3)`), `checkvrm()==0x17` -> `{0xe76x3}` (`vrm3701(0)`), and non-NVL `checkvrm()==0x18 && linux_strix_halo` -> 7-rail `vrmread_free` (`{0xb09x3, 0xb55x4}` with exact `0.25x`/`0.125x`/`0.5x` scaling). Strictly read-only (`editable=false`, `-EINVAL` write-reject). |
| 4 | `actionForce_Sensor` (`ForceSensor`) | `0x8e7540` -> `0x908150` | 81 | `linux` opens `PressureChartWidget` (`"Mounting Pressure"`, 4 corners `NW/NE/SW/SE`, LED combo); `linux-r8` opens `NVLPressureChartWidget` (`"Mount Compass"`, 8 sensors `Inner_*`/`Outer_*`, no LED combo). Menu caption stays `"Force Sensor"`. |
| 5 | `actionControls` (`IntelControls`) | `0x8ec1e0` -> `0x90d450` | 39 | Dispatch unchanged (`sizeof(intel_ctl6)` grew `0x308 -> 0x310`). Inside `intel_ctl6::npu_clicked` (`0x62a700`), MSR `0x150` SET fixes Domain 1 bug (`0x80000111` -> Domain 8 `0x80000811`) and wraps writes with `disable_enable_device(0x8086, 0xd71d, false/true)`. |
| 6 | `actionOCTVB` (`Octvb`) | `0x8eb690` -> `0x90c920` | 33 | `linux-r8` hoists `GLOBAL_IS_NVL` **before** `octvb_support()`, unconditionally opening `octvb5` on NVL even when `octvb_support == false` (Old `linux` returns `Unsupported`). |
| 7 | `actionVF_Points` (`VfPoints`) | `0x8ea930` -> `0x90bb50` | 9 | Behaviorally identical across Old & New Linux ELF: NVL checks `get_oc_ok()` (`DialogRejected` on lock/disable, else `vf_points_nvl` + optional `vfpoints_ring(mode=1)`), non-NVL opens `vf_points_arl`/`vfpoints` + optional `vfpoints_ring(mode=0)`, or silent 0 windows. |
| 8 | `actionV_Clamp` (`VClamp`) | `0x8ed510` -> `0x90e780` | 46 | Behaviorally identical across Old & New Linux ELF: `IS_ARL_GLOBAL` -> `v_clamp3`; else `v_clamp2` iff nested `"CROSS"` (`"IX"` / `"VIII"&&"EXTREME"` / `"X670"`), `"MAXIMUS" && isit_adl()`, `"CIDER"`, or `is_tr5_es()`; else `Unsupported` (`"Not Supported!"`). |
| — | `actionStress_Mem` (`StressMem`) | *(none)* | *(none)* | Permanently unconnected in Old Linux, New Linux, and Windows PE: attached to `menuAMD` pos 24 (`ui+0x258`, `"Stress Mem"`), 0 Qt slots, 0 explicit connects. Modeled explicitly as `MenuAvailability::Reachable` + `MenuBoundary::UnconnectedNoOp` (0 windows, 0 hardware ops). |

---

## 4. Fail-Closed Safety Contracts & Fixed Original Bugs

### 4.1 3-Value `SmbusProbeOutcome` vs `MB_SMB::valid_address(0x20)` False-Positive Quirk
In the original binary (`0x4ca470`), `MB_SMB::valid_address(0x20)` returns `(status & 0x1c) == 0` without checking `INTR` (bit 1 `0x02`) or detecting poll timeouts (`HOST_BUSY` bit 0 `0x01`). When `/dev/mem` fails or BAR is zero, `Read_MMIO64` returns `0x00`, and a hung bus returns `0x01` — both falsely evaluate to `true` and misroute into `nvl_mb3(3)` / `vrm3701(3)`.

R8.1 enforces a strict 4-state contract via `MenuObservation<SmbusProbeOutcome>`:
- `!present` -> `MenuBoundary::MissingObservation` (`"nvl_smbus_probe_20"`).
- `SmbusProbeOutcome::BusError` (driver/BAR error, timeout, `HOST_BUSY 0x01`, `BUS_ERR/FAILED 0x18`, or silent `0x00` without `INTR 0x02`) -> **`MenuBoundary::BusFault`** with **0 windows** (never falls through to `nvl_mb3(3)` or `checkvrm()`).
- `SmbusProbeOutcome::Miss` (clean `DEV_ERR 0x04` NACK on healthy bus) -> proceeds to `checkvrm()`.
- `SmbusProbeOutcome::Hit` (clean `INTR 0x02` with `(status & 0x1d) == 0`) -> `nvl_mb3(3)` / `vrm3701(3)`.

### 4.2 Raw VRM Read-Only Guard, Fractional Scaling & Normalization
- `resolveRawVrmPlan()` sets `editable = false` on every plan; `rejectRawVrmWrite()` returns `-EINVAL` for any non-empty override map, and `decodeR8RawVrmAction` / `decodeR7GlobalRoute` throw `std::invalid_argument` on non-empty edits.
- Per-instance `RawVrmRailSpec::scale` eliminates the original global `vrm_free_Reader_ratio_vec` append-without-clear aliasing across consecutive launches.
- Strix Halo 7-rail scaling (`{0xb09x3, 0xb55x4}`):
  - `VCore`: `[1, 1, 1, 1, 1, 1, 1]`
  - `VCCD`: `[1, 0.25, 0.25, 1, 1, 1, 1]` (`IOut`, `POut` scaled `0.25x`)
  - `VSOC`: `[1, 0.125, 0.125, 1, 1, 1, 1]` (`IOut`, `POut` scaled `0.125x`)
  - `VDDIO A`, `VDDIO B`, `MEMVDD A`, `MEMVDD B`: `[0.5, 1, 1, 1, 1, 1, 1]` (`VOut` scaled `0.5x`)
- NVL `VZEDC` controller list is normalized to 3 matching `0xe74` entries (fixing the original 2-controller / 3-label mismatch).

### 4.3 `intel_ctl6::npu_clicked`, Fixed `disable_enable_device` & `write_sysfs`
In the original binary:
1. `disable_enable_device(uint16_t vendor, uint16_t device, bool enable)` (`0x4d3960`) clobbered `esi` (`device`) before formatting and compared **both** sysfs `vendor` and `device` files against `vendor` (`"0x8086"`), never matching the Intel NPU (`0x8086:0xd71d`).
2. `npu_clicked` (`0x62a700`) ignored `disable_enable_device` and `write_sysfs` return values, ran an unbounded busy-wait on MSR `0x150` GET (`0x80000810`), skipped completion polling on SET (`0x80000811`), and unconditionally showed `"Applied!"`.

`disableEnablePciDevice()` and `executeNpuRatioApply()` in `gui/core/r8_route_actions.cpp` enforce:
- Exact `"0x%04x"` matching on **both** `vendor` (`0x8086`) and `device` (`0xd71d`), skipping unreadable sysfs entries and decoys (`0x8086:0x8086`).
- Strict unsigned decimal ratio validation (`0..255`) and explicit `applyConfirmed` gate (`-EPERM` when unconfirmed; zero sysfs/MSR writes).
- Propagated `write_sysfs` errors (zero MSR writes if unbind fails).
- Bounded GET (`0x80000810`) and SET (`0x80000811`, Domain 8 NPU) busy-bit polls returning `-ETIMEDOUT` instead of infinite spinning, and non-zero mailbox completion code checks returning `-EIO`.
- Exact preservation of the `0x26600` default upper-bit template whenever `(getReadbackLow & 0xffffff00) == 0`.
- Automatic rollback PCI rebind if any MSR step fails after unbind, surfacing `rollbackError` separately without masking the primary `error`.
- `"Applied!"` is reported **only** when unbind, MSR GET, MSR SET + poll, and final PCI rebind all succeed.

---

## 5. End-to-End Product Assertions & 6-Board Cross-Misrouting Matrix

All 7 interior `board_probes` from `docs/validation/r8-linux-inventory.json` are expanded into end-to-end assertions in `gui/tests/r7_global_route_core_test.cpp`:

- **P1 (`0x90f8c2 -> 0x90f9f8`, Intel + `strix=1`):** Menu `Hidden`, slot `Unsupported` (`"Not Supported!"`), 0 windows, never reads `linux_strix_halo`.
- **P2 (`0x90f8c2 -> 0x90f8e7`, AMD + `strix=0`):** Covers all 4 `board_lookup` paths (`tr5_mb2`, `tr5_mb` + 2 `am5_vrm_module`, `am5_mb4`, `am5_mb3`) plus fail-closed `MissingObservation` when `linux_strix_halo` is absent.
- **P3 (`0x90f8c2 -> 0x90f9a2`, AMD + `strix=1`):** Routes to `gpt_mb` (`"GPT MB"`), preempting `WRX90E`/`TRX50`/`AYW`/TR5/Shimada.
- **P4 (`0x90716b -> 0x907183`, NVL + `VZEDC`):** Routes to `nvl_mb2`, short-circuiting before SMBus `0x20` and `checkvrm()` (even on `BusError`).
- **P5 (`0x90716b -> 0x9071c3`, NVL non-`VZEDC` + `0x20 Hit`):** Routes to `nvl_mb3(ctorMode=3)`; `BusError` fails closed to `BusFault` (0 windows); absent probe returns `MissingObservation`.
- **P6 (`0x90716b -> 0x9072a4`, NVL non-`VZEDC` + `0x20 Miss` + `vrm=0x17`):** Routes to `nvl_mb3(ctorMode=0)` (contrasted against Old Linux `nvl_mb + nvl_tuners`).
- **P7 (`0x90716b -> 0x90723c`, NVL non-`VZEDC` + `0x20 Miss` + `vrm!=0x17`):** Routes to `[nvl_mb, nvl_tuners]` plus non-NVL `arl_mb`/`adl_mb` fallbacks.

Cross-misrouting regression coverage explicitly verifies all 6 recovered boards (`WRX90E`, `TRX50`, `X870E`, `W790`, `W890`, `Z790`) plus `Strix Halo` and `NVL / Z990 APEX` against incompatible vendor actions, nested `V_Clamp` filters (`"X670"` requires `"CROSS"`), `Force_Sensor` board filters, and bus-fault fail-closed guards.

---

## 6. Modular Panel Registry & Wave Integrator Hookup

`gui/core/r8_route_actions.h` exports the exact function signature required by `gui/core/board_panel.cpp::findR8PanelAction` (`using RegistryFn = PanelActionTable (*)();`):

```cpp
namespace octool { namespace core {
PanelActionTable r8RouteActions();
} }
```

Registered `"global"` offline capture actions:
1. `r8-raw-vrm-plan` (`editable = false`): Full Raw VRM controller/rail resolution + optional 7-column scaled telemetry readback + write-reject.
2. `r8-force-sensor` (`editable = false`): Edition-aware startup visibility & widget/sensor layout (`PressureChartWidget` vs `NVLPressureChartWidget`).
3. `r8-npu-apply` (`editable = true`): Offline mock-bus / mock-sysfs simulation of `executeNpuRatioApply` supporting `npu_ratio` and `apply_confirmed` overrides.
4. `r8-platform-detect` (`editable = false`): Replay of `detectStrixHaloAndGpt`, `detectGnrSpR8`/`Legacy`, `evaluateCheckVrmR8`, and `evaluateSmbus20Status`.

In addition, `"edition": "linux-r8"` works directly through the already-registered `"global"` / `"startup-menu"` and `"global"` / `"menu-route"` actions in `decodeR7GlobalRoute`.

---

## 7. Verification Status & Scope Boundaries

- **Verified locally (Windows host, isolated `.tmp-codex\dev-r81\`):**
  - Compiled cleanly in strict C++11 with **0 warnings / 0 errors** under **MSVC 19.44** (`/W4 /WX /MT`, tests with `/FI.../test_assertions.h`) and **Clang 23.1.7** (`-std=c++11 -O3 -Wall -Wextra -Werror -UNDEBUG -static`, PE import audit confirmed 0 dynamic `libunwind.dll`/`libc++.dll` imports).
  - `r7_global_route_core_test`: **492 typed routes, 17 decoded menu captures, 20 rejected captures** — PASS on both MSVC and Clang.
  - `r8_route_actions_core_test`: **5 scenario groups, 162 assertions** — PASS on both MSVC and Clang.
  - All **12/12** shipped `analysis/fixtures/r7-global-route-*.json` fixtures replayed through `decodeBoardPanelCapture()` — PASS.
  - **5/5 mutation checks** (reintroducing `esi` clobber, SMBus `0x00` false-positive, silent default of missing `linux_strix_halo`, `BusError` fallthrough, and Domain 1 `0x80000111` bug) confirmed test failure when each guard is broken and full pass on the intact tree.
- **Not run in Wave 1 (pending Wave Integrator / Linux CI / Hardware Acceptance):**
  - Integration into `gui/core/board_panel.cpp`, `gui/core/r8_core_{sources,tests}.cmake`, `gui/r8_gui.pri`, `cli/`, Linux Ubuntu 24.04 ASan/UBSan CI, and live hardware validation on physical Strix Halo / NVL platforms.

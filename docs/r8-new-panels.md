# R8.3a New Linux Panels (`gpt_mb`, `nvl_mb3`, `NVLPressureChartWidget`)

This document records the durable architecture, hardware wire protocols, safety fixes (`SafeHardwareWrite` vs `FaithfulElfReplay`), Qt 5 GUI design, offline capture registry, and verification results for the three new/replaced R8.3 Linux motherboard and mounting-pressure UI subsystems.

## 1. File Map & Layer Separation

All portable logic lives strictly under `gui/core/` (strict C++11, zero Qt/OS dependencies, coding against [`r8_hw_transport.h`](../gui/core/r8_hw_transport.h) and [`board_panel_registry.h`](../gui/core/board_panel_registry.h)), while Qt 5 widgets live under `gui/` with zero `QtCharts` external dependency breakage so they compile cleanly on both distro Qt 5.15.13 (`qtbase5-dev`) and static EL7/EL8 Qt 5.15.18 SDKs.

| Layer | File | Purpose |
|---|---|---|
| Portable Core | [`r8_new_panels.h`](../gui/core/r8_new_panels.h), [`r8_new_panels.cpp`](../gui/core/r8_new_panels.cpp) | `R8GptMbController`, `R8NvlMb3Controller`, `R8NvlPressureEngine`, old 4-corner `EC_FORCE_SENSOR` compat, and `r8NewPanelsActions()` offline decoders |
| Portable Core Tests | [`r8_new_panels_core_test.cpp`](../gui/tests/r8_new_panels_core_test.cpp) | Deterministic mock-bus unit tests for MSVC `/W4 /WX`, Clang `-Wall -Wextra -Werror`, and Linux GCC ASan+UBSan |
| Qt 5 GUI Widgets | [`r8_new_panels_widget.h`](../gui/r8_new_panels_widget.h), [`r8_new_panels_widget.cpp`](../gui/r8_new_panels_widget.cpp) | `R8GptMbPanel`, `R8NvlMb3Panel`, `R8NvlPressureWorker`, custom `QPainter` `R8NvlPressureChartView`, and `R8NvlPressureChartWidget` |
| Qt 5 GUI Tests | [`r8_new_panels_gui_test.pro`](../gui/tests/r8_new_panels_gui_test.pro), [`r8_new_panels_gui_test.cpp`](../gui/tests/r8_new_panels_gui_test.cpp) | Standalone Qt 5 Test suite verified under both `QT_QPA_PLATFORM=offscreen` and `Xvfb` + `QT_QPA_PLATFORM=xcb` |

---

## 2. Policy Separation (`SafeHardwareWrite` vs `FaithfulElfReplay`)

Every controller supports `octool::core::R8PanelPolicy`:

- **`R8PanelPolicy::SafeHardwareWrite` (Default for all live Qt 5 panels):** Enforces strict decimal input validation before issuing any bus write, balanced RAII `R8EcArbitrationGuard` (`stopEc`/`startEc`), explicit bounds/clamp invariants preventing wraparound or OOB indexing, proper error propagation, zero memory/object leaks, and cooperative cancellable worker shutdown.
- **`R8PanelPolicy::FaithfulElfReplay` (Offline capture & differential parity witness):** Preserves verified original Linux ELF quirks (`legacy_quirk`s) so unit tests and offline JSON captures can verify exact behavioral correspondence and confirm every safety fix via differential assertions.

---

## 3. `gpt_mb` — Strix Halo Motherboard Tuning Panel

### 3.1 Backends & Scaling

1. **`vrm2825` at EC-SMBus `0x42`** (EC arbitration clears bit 6 of EC bank 0 `0x40`, then `stopEc`/`startEc`):
   - **Vcore / VCCD / VSOC** (pages `0 / 1 / 2`): manual override gated by `0x5f` bit 9 (`0x0200`); readout `raw16(0x21) * 5 mV` (`0` when bit 9 clear). Writes `v <= 4` clear `0x5f` bit 9 (auto mode) without writing `0x21`; `v >= 5` sets bit 9 and writes `v / 5` (clamped `<= 1550 mV`).
   - **OCP Limits** (pages `0 / 1 / 2`): read `(word(0x76) >> 8)` scaled by rail-specific LSBs (**`2 A/LSB` VCore**, **`1 A/LSB` VCCD**, **`0.5 A/LSB` VSOC**). Writes update `0x76`, `0x75`, and `0x5f |= 0x0008`.
   - **VMin / VMax** (page `0`): `get_vmin` = `(word(0x2b) & 0xff) * 5 mV`; `get_vmax` = `(word(0x24) & 0xff) * 20 mV`. Writes preserve the upper byte of `0x2b` / `0x24`.
2. **`vrm2901` at EC-SMBus `0x48`** (wrapped in `R8EcArbitrationGuard`):
   - **Strix Halo (`strixHalo == true`):** `245 + 5 * raw16(0x21)`. Pages `0` (`VDDIO A`) and `1` (`VDDIO B`) check `(word(0x62) & 0x1f) == 7` (returning `0` when inactive); pages `2` (`MemVDDQ A`) and `3` (`MemVDDQ B`) read `0x21` directly. Writes set `0x62 = 0x5007` and `0x21 = (v - 245) / 5` (clamped `<= 1700` for VDDIO A/B, `<= 2000` for MemVDDQ A/B).
   - **Non-Strix Halo (`strixHalo == false`):** `490 + 10 * raw8(0x21)`; writes `0x21 = (v - 490) / 10`.
3. **EC-SMBus Auxiliary Device `0x28`** (direct byte access, no `stopEc`/`startEc`):
   - **`0x02` (`DRAM VDD A Offset`) & `0x03` (`DRAM VDD B Offset`):** base `0 mV`, `10 mV/LSB`, normal sign-magnitude (`bit 7 = 1` negative, `bit 7 = 0` positive).
   - **`0x01` (`1V8`):** base `1800 mV`, `10 mV/LSB`, **inverted bit-7 polarity** (`bit 7 = 1` positive `+mag`, `bit 7 = 0` negative `-mag`).

### 3.2 Refresh Order, Buttons & Resolved `legacy_quirk`s

- `refresh()` runs the exact 12-step hardware read sequence (reading `VMin` before `VMax`, publishing `label_39` VMax then `label_42` VMin).
- `pushButton` (10 voltage rails) and `pushButton_2` (3 OCP rails) display `"Write"` / `"Applied!"` on success; `pushButton_5` (VMax/VMin) shows no confirmation popup on success and refreshes directly.
- **Fixes in `SafeHardwareWrite`:**
  - Parses `DRAM VDD A/B Offset` as **signed** `int32_t` clamped to `[-1270, +1270] mV` (fixing the original `toUInt` bug that turned `"-50"` into `0x00`).
  - Validates all non-empty inputs before writing (invalid text produces `-EINVAL` and `0` hardware writes instead of silently writing `0` / underflowing `vrm2901`).
  - Clamps `1V8` to `[530, 3070] mV`, `VMax` to `[0, 5100] mV`, `VMin` to `[0, 1275] mV` (8-bit hardware register ceiling without wraparound), and rejects negative OCP inputs.
  - `R8EcArbitrationGuard` guarantees `startEc()` runs even when `vrm2901` `(0x62 & 0x1f) != 7` or a bus error occurs (fixing the original EC-stop leak), and zero-leaks controller state on destruction.

---

## 4. `nvl_mb3` — Nova Lake Dual-Mode (`mode == 3` vs `mode == 0`) Panel

### 4.1 Transport Dispatch & Shared Widget Visibility

- **Mode `3` (`R8NvlMb3Mode::NvlI2cAndMbSmb`):** `vrm3701(3)` at `0x40` over `NVL_I2C_MASTER` (skips `vrm2308` `0xef/0x24/0x64` init, writes page `0` only, zero `stopEc`/`startEc`), plus 9 aux rails over `MB_SMB`.
- **Mode `0` (`R8NvlMb3Mode::EcSmbus`):** `vrm3701(0)` at `0x40` over EC-SMBus wrapped in a single outer `R8EcArbitrationGuard` (runs `vrm2308` `0xef/0x24/0x64` init + page `0`, eliminating premature inner `startEc()` from nested `set_loop`), plus 9 aux rails over EC-SMBus.
- **Invalid Modes (`mode` outside `{0, 3}` or missing transports):** Cleanly rejected (`isValid() == false`, returns `-EINVAL`/`-ENODEV`, disables live apply/save/load controls in Qt UI; **never dereferences NULL**).
- **Widget Visibility Invariant:** Both `mode == 3` and `mode == 0` unconditionally hide the exact same **13 widgets** (`label_24`, `label_25`, `label_37`, `label_38`, `lineEdit_18`, `lineEdit_12`, `label_39`, `label_40`, `label_41`, `label_42`, `lineEdit_19`, `lineEdit_20`, `pushButton_5`) while keeping horizontal separator `line_2` visible.

### 4.2 Auxiliary SMBus Rails & `vrm3701` Fixes

| Rail | `(addr, cmd)` | Base (mV) | Bit-7 Polarity | Safe Clamp (mV) |
|---|---:|---:|---|---|
| `VNNAON` | `(0x20, 1)` | `770` | **Inverted (`1 => +`, `0 => -`)** | `[0, 1800]` (`max 0xe7`) |
| `VCCIO` | `(0x20, 2)` | `1250` | **Inverted (`1 => +`, `0 => -`)** | `[0, 2300]` (`max 0xe9`) |
| `MC Volt` | `(0x20, 3)` | `1100` | Normal (`1 => -`, `0 => +`) | `[0, 2370]` |
| `1.8V_CPU` / `1.8V_Quiet` / `1.8V_A` | `(0x22,1)` / `(0x22,2)` / `(0x2a,2)` | `1800` | Normal | `[530, 3070]` |
| `1.8V_SOC` | `(0x22, 3)` | `1800` | Normal | `[530, 3000]` (`max 0x78`) |
| `0.85V` / `1.25V` | `(0x2a,1)` / `(0x2a,3)` | `850` / `1250` | Normal | `[0, 2120]` / `[0, 2520]` |

- `refresh()` runs 8 VRM reads, 9 aux byte reads, and emits all **19 labels** in exact order (including hidden `label_25 = "770"` and `label_38 = "1250"`). Failed reads surface `"ERR"` instead of decoding uninitialized stack bytes.
- **Fixes in `SafeHardwareWrite`:**
  - `wr_vcore2` targets **loop 1 (GT)** instead of overwriting loop 0 (Vcore) (`0x232720` ICF-fold bug preserved in `FaithfulElfReplay`).
  - `v == 0` on Vcore, GT, and VCCSA calls `wroff(loop, 0)` only, keeping bit 11 (`0x0800`) clear (auto mode).
  - `rd_offset` sign-extends `int8_t` before multiplying by `5` (full `[-640, +635] mV`) and always releases EC arbitration.
  - `wr_ll` / `wr_ll3` validates `1 <= level <= 7`, preventing `level <= 0` negative OOB indexing.
  - `.vro` Save (`pushButton_3`) uses true bit-7 decoding on `(0x20, 1)` VNNAON & `(0x20, 2)` VCCIO instead of the original `mag >= 13` bug (`r8NvlDecodeLegacyBuggyVroInvertedRail` preserved as parity oracle).
  - `.vro` Load (`pushButton_4`) validates all 14 rows (`>= 14`, non-empty, finite numbers) before any hardware write (never throws uncaught `std::out_of_range`), clamps Vcore `<= 2400`, VCCSA `<= 2000`, and uses consistent VCCIO `<= 2300` (`0xe9`) vs original Load's `2200` (`0xdf`).
  - `pushButton_5` is a clean no-op; controller ownership is value-based with zero heap leaks.

---

## 5. `NVLPressureChartWidget` ("Mount Compass") & Legacy `PressureChart` Compat

### 5.1 New 8-Sensor Mount Compass (`R8NvlPressureEngine` + `R8NvlPressureChartWidget`)

- **Sensors & Polling:** 8 sensors (`Inner_NW`, `Inner_NE`, `Inner_SW`, `Inner_SE`, `Outer_NW`, `Outer_NE`, `Outer_SW`, `Outer_SE`) polled from EC bank `2`, offsets `0x0b..0x12` at `100 ms` intervals via 2-arg `done(int index, int percent)` batched at `index == 7`. No LED Mode `QComboBox`.
- **Visual & Styling Parity (Raw-ELF Audited):**
  - Full-chart vertical gradient background with **5 distinct stops** (`0.00`, `0.25`, `0.50`, `0.75`, `1.00`, fixing the original duplicate `0.25` stop bug).
  - Solid 1px **`Qt::white`** horizontal reference lines with left-aligned bold white labels **`"Max Tight"`, `"High"`, `"Mid"`, `"Low"`, `"Loose"`** at `100 / 75 / 50 / 25 / 3%`.
  - 8 warmth-colored vertical bars (`warmthColor(v)` using `0/25/75/100` breakpoints + Qt5 `lighter(108)` HSV math) with 10pt Arial Bold **`Qt::white`** labels (sensor name **above**, `"<val>%"` **below**), plus an embedded polar/compass NW/NE/SW/SE rosette indicator.
- **Safety & Memory Fixes:**
  - Pure `QPainter` `R8NvlPressureChartView` with fixed `std::array<int, 8>` storage — fixes the original size-4 `displayValues` heap OOB on sensors `4..7`, eliminates the 128-item/100ms `QGraphicsSimpleTextItem` leak, and removes any `QtCharts` link dependency.
  - EC read faults (`readFailed`) and watchdog expiration (`staleTimeoutMs`) immediately clear bars and bottom readouts to `0` / `"--"` with a visible stale/fault banner.
  - Cooperative `stopRequested_` + `<= 10 ms` sleep slices ensure `closeEvent()` and destructor exit cleanly without hanging, and reopening a fresh `R8NvlPressureChartWidget` resumes monitoring cleanly.

### 5.2 Legacy 4-Corner `EC_FORCE_SENSOR` Compatibility

- Reads EC bank `3` big-endian pairs `{0x00/01, 0x02/03, 0x0c/0d, 0x26/27}` (`NW`, `NE`, `SW`, `SE`), scales `raw16 * 3225 uV/LSB` clamped to `[2400000, 3200000] uV`, evaluates the exact raw-ELF quadratic constant `0x4a2efe44fe5 == 5097855930341LL` (`((uV^2 * 533325 / 1e6) - 3298000 * uV + 5097855930341) / 520000`, preserving unclamped signed values in `FaithfulElfReplay` and clamping `>= 0` in `SafeHardwareWrite`), computes bar height `% = (int)(100.0 - ((double)(float)volt_mV - 2400.0) * 0.125)`, and supports LED mode read/write on EC bank `1` offset `0xa0`.

---

## 6. Offline Capture Registry (`r8NewPanelsActions()`)

Exact exported signature for Wave Integrator hookup in `gui/core/board_panel.cpp`:

```cpp
namespace octool { namespace core {
PanelActionTable r8NewPanelsActions();
} }
```
*(Returns `PanelActionTable` by value, matching `gui/core/board_panel.cpp::findR8PanelAction`'s `using RegistryFn = PanelActionTable (*)();` directly with zero adapter thunk.)*

Registered actions (8 entries):

| Board | Action | Editable | Decoder |
|---|---|---:|---|
| `gpt` | `gpt-mb-refresh` | `false` | `gpt_mb` refresh snapshot |
| `gpt` | `gpt-mb-apply` | `true` | `gpt_mb` `pushButton` / `pushButton_2` / `pushButton_5` simulation |
| `nvl` | `nvl-mb3-refresh` | `false` | `nvl_mb3` mode `3` / `0` refresh snapshot (incl. 13 hidden widgets) |
| `nvl` | `nvl-mb3-mode3-apply` | `true` | `nvl_mb3(3)` `pushButton` / `pushButton_2` simulation |
| `nvl` | `nvl-mb3-mode0-apply` | `true` | `nvl_mb3(0)` `pushButton` / `pushButton_2` simulation |
| `nvl` | `nvl-mb3-profile` | `true` | `nvl_mb3` 14-row `.vro` CSV Save/Load simulation |
| `global` | `nvl-pressure-chart` | `false` | Mount Compass 8-sensor EC bank 2 decode |
| `global` | `old-pressure-chart` | `false` | Legacy 4-corner EC bank 3 + bank 1 `0xa0` LED mode decode |

---

## 7. Verification Summary & Hardware Boundaries

- **Windows MSVC 19.44.35230 (`/O2 /MT /W4 /WX`, `/FIgui/tests/test_assertions.h`):** `r8_new_panels_core_test` compiled cleanly (0 warnings, 0 errors) and passed (`r8_new_panels core: 4 scenario groups passed`).
- **Windows Clang 23.1.7 (`-std=c++11 -O2 -Wall -Wextra -Werror -UNDEBUG -static -pthread`):** Compiled cleanly (0 warnings, 0 errors; PE import audit verified **0** dynamic `libunwind.dll`/`libc++.dll`/`libwinpthread-1.dll` dependencies) and passed (`r8_new_panels core: 4 scenario groups passed`).
- **Offline Ubuntu 24.04.5 LTS QEMU VM (`Linux 6.8.0-151-generic`, overlay `.tmp-codex/vm-r8/r83-new-ui/`, log `.tmp-codex/dev-r83-new-ui/linux-vm-gui-test.log`):**
  - **GCC 13.3 + ASan + UBSan (`-std=c++11 -O0 -g -Wall -Wextra -Werror -UNDEBUG -fsanitize=address,undefined`, `ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1`):** Compiled cleanly (0 warnings) and passed (`r8_new_panels core: 4 scenario groups passed`, 0 leaks / 0 UB / 0 OOB, incl. `VSOC OCP = 2000000000` and `.vro` `1e30`/`-1e30` `float-cast-overflow` guards).
  - **Qt 5.15.13 (`qmake` + `make -j4`, `-Wall -Wextra -Werror`, zero `QtCharts` dependency):** Built `r8_new_panels_gui_test.pro` cleanly with 0 warnings.
  - **`QT_QPA_PLATFORM=offscreen`:** **`6 passed, 0 failed, 0 skipped`** (`1011 ms`; `NVLPressureChartWidget` close+destroy under EC fault: `11 ms`; verified `stopMonitoring() -> startMonitoring()` restart resumes live polling and clears stale state).
  - **`Xvfb :99` + `QT_QPA_PLATFORM=xcb`:** **`6 passed, 0 failed, 0 skipped`** (`908 ms`; `NVLPressureChartWidget` close+destroy under EC fault: `9 ms`; verified `stopMonitoring() -> startMonitoring()` restart resumes live polling and clears stale state).
  - VM shut down cleanly (`0` remaining QEMU processes; read-only base image SHA-256 `2b055920c22630ed6bd64555fd77e1174c4eb4ac340beb617f455644b0fe893b` re-verified unchanged).
- **Physical Hardware & Qt 5.15.18 Static SDK Boundary:** Live physical Strix Halo (`vrm2825`/`vrm2901`/`0x28`), Nova Lake (`vrm3701`/`NVL_I2C_MASTER`/`MB_SMB`), and physical Mount Compass EC bank 2 hardware transactions are **unverified on physical hardware** (verified offline against deterministic mock transports and raw-ELF binary specifications only). Full Qt 5.15.18 static SDK build & CI integration remain pending Wave Integrator hookup (`未运行，等 CI`).

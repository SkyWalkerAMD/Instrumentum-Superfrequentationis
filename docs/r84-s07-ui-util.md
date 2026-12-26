# R8.4-S07 Shared UI, Charting, Affinity & PF-Monitor Core (`r84_s07_ui_util`)

This document records the durable architecture, reverse-engineered binary evidence, fail-closed safety remediations, and verification coverage for **Slice `R8.4-S07`**:

- **Core Header:** `gui/core/r84_s07_ui_util.h` (strict C++11, zero Qt/OS/driver headers)
- **Core Implementation:** `gui/core/r84_s07_ui_util.cpp`
- **Core Unit & Mutation Tests:** `gui/tests/r84_s07_core_test.cpp`
- **Primary ELF Source:** `octool-linux/octool` (SHA-256 prefix `75c193b7...`, x86-64 ELF) vs archived R8.0 baseline (`44598dc8...`)
- **Hub Contracts Aligned Against:** `gui/core/board_panel_registry.h`, `gui/core/r8_hw_transport.h`, `gui/core/board_panel.h`, `gui/core/bounded_json.h`

---

## 1. Complete 18-Class Inventory (16 Qt Classes + 2 Helpers)

All 18 S07 classes are registered in `octool::core::r84S07ClassInventory()` and modeled headlessly in C++11 under dual execution policy `R84S07Mode::SafeHardwareMode` (default) vs `R84S07Mode::FaithfulElfReplay` (opt-in test/capture witness):

| # | Original Class | Superclass | QObject | ELF `sizeof` | Primary Ctor VA | MainWindow Action | Core Model / Entrypoint |
|---:|---|---|:---:|---:|---|---|---|
| 1 | `FontControlWidget` | `QWidget` | Yes | `0x40` | `0x501fa0` | `actionFont_Size` (`0x9081d0`) | `R84FontControlModel` |
| 2 | `Chart` | `QtCharts::QChart` | Yes | `0x248` | `0x7559c0` | *(shared)* | `R84ChartModel` |
| 3 | `Plot_2` | `QFrame` | Yes | `0x40` | `0x97c8d0` | *(shared)* | `R84Plot2Model` |
| 4 | `Plot_3` | `QFrame` | Yes | `0x40` | `0x97cc70` | *(shared)* | `R84Plot3Model` |
| 5 | `GraphicsView` | `QGraphicsView` | Yes | `0x50` | inlined in `Plot_2` | *(shared)* | `R84GraphicsViewModel` |
| 6 | `GraphicsView2` | `QGraphicsView` | Yes | `0x50` | inlined in `Plot_3` | *(shared)* | `R84GraphicsView2Model` |
| 7 | `Graphics_view_zoom` | `QObject` | Yes | `0x50` | `0x502490` | *(shared)* | `R84GraphicsViewZoomModel` |
| 8 | `mwindow4` | `QWidget` | Yes | `0x168` | `0x931330` | *(shared)* | `R84MWindow4Model` |
| 9 | `mwindow5` | `QWidget` | Yes | `0x3d0` | `0x935180` | *(shared)* | `R84MWindow5Model` |
| 10 | `mwindow6` | `QWidget` | Yes | `0x288` | `0x93f080` | *(shared)* | `R84MWindow6Model` |
| 11 | `mwindow7` | `QWidget` | Yes | `0x388` | `0x660e00` | *(shared)* | `R84MWindow7Model` |
| 12 | `affinity` | `QWidget` | Yes | `0x5c8` | `0x6d3a00` | `actionSet_Affinity` (`0x906330`) | `R84AffinitySession` |
| 13 | `Hotkey_Thread` | `QThread` | Yes | `0x10` | inlined in `affinity` | *(worker)* | `R84HotkeyThreadModel` |
| 14 | `Affinity_Thread1` | `QThread` | Yes | `0x1d0` | inlined in `affinity` | *(worker)* | `R84AffinityThread1Model` |
| 15 | `Affinity_Thread2` | `QThread` | Yes | `0x1d8` | inlined in `affinity` | *(worker)* | `R84AffinityThread2Model` |
| 16 | `mainwindow2` | `QMainWindow` | Yes | `0x240` | 6 overloaded ctors | `actionPower_Freq_Chart` (`0x906b50`) | `R84MainWindow2Model` |
| 17 | `Callout` | `QGraphicsItem` | No | `0x88` | `0x755700` | *(helper)* | `R84CalloutModel` |
| 18 | `GraphicsLineItem` | `QGraphicsLineItem` | No | `0x10` | `0x82e790` | *(helper)* | `R84GraphicsLineItem` / `makeGraphicsLineItem` |

---

## 2. Old-vs-New ELF Delta: `FontControlWidget::applyFontSize()`

`FontControlWidget::applyFontSize()` is the **sole semantically changed method across S01 + S07** between the archived R8.0 ELF (`0x4ef790`, 478 B) and the New Linux ELF (`0x502280`, 522 B):

- **Old ELF (`0x4ef790`):** Iterated `QApplication::allWidgets()` calling `widget->setFont(appFont)`, overwriting every widget's font family, weight, italic flag, and monospace metrics (breaking `Courier 10 Pitch` hex dumps in debug/memory panels).
- **New ELF (`0x502280`):** Clones each widget's existing `QFont`, mutates **only** `setPointSize(newSize)`, invokes `setFont()`, `updateGeometry()`, `update()`, and forces stylesheet recomputation via `qApp->setStyleSheet(qApp->styleSheet())`.
- **`R84FontControlModel` Safety Policy:**
  - Constructor falls back to `10` pt when initial app font size `<= 0` and sets button text `"Apply Font Size"`.
  - `SafeHardwareMode` validates strict base-10 integers (`-EINVAL` on empty/non-numeric/`<= 0`), enforces safe bounds **`[6, 48]` pt** (`-ERANGE` unless `clampOutOfRange = true`), preserves widget family/weight/italic/monospace, and tracks stylesheet refreshes.
  - `applyFontSizeOldElfWitness()` provides an explicit regression contrast reproducing the Old-ELF font-clobbering behavior.

---

## 3. Shared Charting, Plot Views & `mwindow4..7` Safety Remediations

| Class | Verified ELF Bug / Hazard | `SafeHardwareMode` Fix | `FaithfulElfReplay` Witness |
|---|---|---|---|
| `Callout` | **CRITICAL UAF/Double-Free (`0x755660`):** `~Callout()` calls virtual destructors on non-owned `m_chart` (`+0x78`) and `m_series` (`+0x80`). | Stores `std::weak_ptr<int>` non-owning observer tokens; `destroyCallout()` never touches chart/series lifetime. | Sets `legacyWouldDestroyChart` / `legacyWouldDestroySeries` without executing UB. |
| `Chart` | `~Chart()` (`0x7563e0`) leaks `axis2` & `d2` across groups `1..7` plus unreparented `titles`. | All 8 channel groups (`0..7`) owned strictly by value (`0` leaks). | Reports `leakedAxis2Count = 7`, `leakedD2Count = 7`, `leakedTitles`. |
| `GraphicsLineItem` | Non-standard ctor parameter order `(x1, x2, y1, y2)` (`0x82e790`). | `makeGraphicsLineItem(penColor, penWidth, x1, x2, y1, y2)` maps cleanly to `p1=(x1,y1)`, `p2=(x2,y2)`. | Identical parameter order. |
| `Plot_2`, `Plot_3` | **CRITICAL UB (`0x97ca80`, `0x97ce70`):** Both destructors `delete` an uninitialized pointer at `[this + 0x38]`. | Explicitly zero-initializes `auxiliaryPtr38_ = nullptr`; zero raw `delete`. | Records `legacyWouldDeleteUninitPtr38 = true` without executing UB. |
| `GraphicsView` | `~GraphicsView()` (`0xa976c0`) leaks `QPoint *lastPos` (`+0x40`). | Stores `lastPos_` by value (`R84IntPoint`); safe zoom clamp `[0.05, 100.0]` on wheel `1.05x`/`0.95x`. | Records `leakedLastPos = true`. |
| `GraphicsView2` & `mwindow7` | `mwindow7::resizeEvent` (`0x65f847..0x65f901`) connects 4 signals without disconnecting (stacking duplicates on every resize) and connects undeclared `mousehaspressed_right_button()` / `mousehasreleased_right_button()` on `GraphicsView2` (`0x1c4d500`), breaking right-click drag editing. | `R84GraphicsView2Model` declares all 4 signals; `R84MWindow7Model::onResize()` disconnects & deduplicates so connection count stays `1`; right-click diagonal probe `±2.0` (`BoundedIntersection`) & `releasePos()` emit `R84RightReleaseEvent(curveIdx, startX, startY, endX, endY)`. | Returns `-ENOENT` on right-button signals and stacks duplicate `MouseMoved` / `MousePressed` connections on repeated resizes. |
| `Graphics_view_zoom` | Unclamped exponential wheel scale `1.0015^angleDelta`. | Preserves `ControlModifier` default (`NoModifier` for `mwindow7`), `5.0 px` mouse-move deadzone, cursor-anchored re-centering, and safe `[0.1, 50.0]` clamp. | Unclamped scaling. |
| `mwindow4` | `QColor(rand()%255+3, ...)` generates invalid values `256..257` collapsing curves to black. | `generateMWindow4Color()` clamps RGB channels to valid `[0, 255]` (`valid = true`). | Marks `256..257` as `(0, 0, 0, valid = false)`. |
| `mwindow4..7` | Process-global `_mwindow4isClosed` (`0x1cca934`), `_mwindow5isClosed` (`0x1cca936`), `_mwindow6isClosed` (`0x1cca938`), `_mwindow7isClosed` (`0x1cba4e0`) cause concurrent windows to collide. | Per-instance `closed_` flag on every `R84MWindow4..7Model`. | Optional `R84LegacyClosedWitness` reproduces exact cross-instance collision. |

### Exact Shared Plot Math (`mwindow5` / `mwindow6` / `mwindow7`)
- **`computeCurveBounds()`:** Handles empty curves cleanly, applies `999999999.0` / `-999999999.0` sentinels and `0.001` zero-span guard.
- **`checkXyDeoverlap()` (`0x933b30`):** When `|x - px| < 15.0 && |y - py| < 15.0`, shifts `y += (y >= py) ? 15.0 : 40.0`.
- **`getPiecewiseFactor()` (`0x933c50`, `0x933d30`):** Evaluates `[breaks[k], breaks[k+1]) -> weights[k] / divisor` with `0.05` fallback and zero-divisor guard.
- **`computeHeatmapRatioRb()` (`0x9341d0`):** Exact 6-band ratio `q = a / b` (`1.0005 / 1.1 / 1.2 / 1.3 / 1.4`) with zero-divisor guard and `[0, 255]` clamping.
- **`computeHeatmapAvgRb()` (`0x934340`):** Exact 6-band mean `m = 0.5*(a + b)` (`0.88 / 0.7 / 0.5 / 0.4 / 0.3`).
- **`segmentIntersectsDiagonalProbe()`:** Exact closed 2D segment-segment intersection (`QLineF::BoundedIntersection`) against `(sx - 2, sy - 2) -> (sx + 2, sy + 2)`.

---

## 4. `affinity` + `Hotkey_Thread` + `Affinity_Thread1` + `Affinity_Thread2`

- **Safe Thread-List Parser (`parseThreadIdList`):** Uses `std::istringstream` and multi-word 64-bit masks (`R84CpuMask::maskWords`, supporting `>64` logical CPUs such as 128C/256T servers), completely eliminating the raw 32-byte `std::string::c_str()` stack over-read in `Affinity_Thread1` / `affinitywhileloop`.
- **Injectable Linux Affinity Contract (`R84ProcessAffinityBackend`):** Replaces the empty Linux no-op stubs (`0x3b14b0..0x3b1500`) with a clean `/proc` + `sched_setaffinity(2)` seam supporting Dump Affinity (`applyDumpAffinity` with `.exe` basename matching) and ALT+D/E/F (`wparam 4/5/6` via GUI-thread job snapshot in `R84AffinityThread1Model`).
- **Live OC Engine (`R84AffinityThread2Model`, `wparam 7/8/9`):**
  - Enforces hard VCore safety cap **`<= 1850 mV`** (`0x73a`, `vcoreClamped = true`).
  - Enforces safe VCore/Ratio sequencing: **VCore BEFORE Ratio** on upshift (`targetRatio > currentRatio || targetVcore > currentVcore`), **Ratio BEFORE VCore** on downshift (`targetRatio <= currentRatio && targetVcore <= currentVcore`).
  - Covers all 3 verified platforms:
    1. `IntelAdlRpl`: Ratio sink + `VRM_PARENT::wr_vcore` + `wr_cg_bclk_fd0`.
    2. `IntelSpr`: Ratio sink + MSR `0x150` OC mailbox `0x80000010`/`0x80000011` with bounded `RUN_BUSY` polling (`-ETIMEDOUT`), truncating `int(mv / 0.9766129)` packed into bits `[19:8]` + Override bit `20` (`0x00100000`) while preserving Ratio `[7:0]` and Offset `[31:21]` (`0xFFE000FF`), plus `wr_cg_bclk_fd1` + discovered PCI `8086:3252` BDF (`hasSprPciBdf` fail-closed `-ENODEV` guard) offset `0x80` checking upper-16 `"BC"` (`0x4243`) signature before writing `0x42430000 | uint16_t(bclkMhz * 100.0)` (`-ERANGE` if `> 65535`).
    3. `AmdRaphaelTr5`: `Wr_ocvid(0x5aa = 1450)` + `Wr_AMD_freq(ratio * 100)` + `VRM_PARENT::wr_vcore` + `eclkMode` (`0` -> `amdMmio`, `1` -> `fd1 + Scratch0`, `else` -> `fd0 + Scratch1`).
  - **TR5 ES NULL-Deref Fix:** When `isTr5Es == true` and `eclkMode == 0` with absent `amdMmio`, fails closed with `-ENODEV` (`tr5NullGuardTriggered = true`) instead of dereferencing `nullptr`.
  - **Zero Global `affinity_amdio` Double-Free:** Each `R84AffinitySession` owns its `std::unique_ptr<R84AmdMmioClock>` exclusively.
  - **Clean Worker Lifecycle:** `R84HotkeyThreadModel`, `R84AffinityThread1Model`, and `R84AffinityThread2Model` use `std::mutex` + `std::condition_variable` (eliminating `affinitywhileloop2()`'s GUI-thread spinlock) and deterministically cancel & `join()` in `closeSession()` / `~R84AffinitySession()`.

---

## 5. `mainwindow2` (All 6 Overloaded Modes, Telemetry & Dynamic VClamp)

### 5.1 All 6 Constructor Modes (`R84MainWindow2Model`)
1. **Ctor 1a (`createMode1(1, vrmCode)` — PF Monitor):** Title `"PF Monitor"` / `"Power Freq Monitor"`, checkboxes `1..8` visible & checked (`9..12` hidden), `1000 ms` timer, exact axis ranges (`Time [0,10]` 5 ticks, `Voltage [-5,10]`, `Power [-5,300]`, `VRM/Core Temps [0,200]`, `Core Freqs [0,6000]`). **Fixes CRITICAL `exit(0)` (`0x92335b`):** on unsupported VRM (`vrmCode == 0`), returns `initError = -ENODEV`, disables polling, sets `"VRM not supported!"`, and NEVER terminates the host process (`FaithfulElfReplay` records `wouldExitProcess = true`).
2. **Ctor 1b (`createMode1(2, ...)` — Cores Scaling):** `"Cores Scaling"`, all 12 checkboxes hidden, static 7 benchmark curves (`"CineBench R11.5"`, `"CineBench R15"`, `"GeekBench 3"`, `"GPUPi"`, `"WPrime 32M"`, `"WPrime 1024M"`, `"X265 4K"`), X-axis `"Num Cores"`.
3. **Ctor 2 (`createLiveVfCurve`):** `"VF Curve"` / `"Estd VMin VF Curve"`, checkboxes `9..12` visible (`"Actual Vout"`, `"VID from Controller"`, `"Curve by Setting"`, `"Curve by Vout"`), `1000 ms` `tickLiveVfCurve`.
4. **Ctors 3, 4, 5 (`createStaticMultiCurveBool`, `createStaticMultiCurveAmd3`, `createStaticMultiCurveAmdInt`):** Static multi-curve viewers, all 12 checkboxes hidden, `tooltip_generic`.
5. **Ctor 6 (`createDynamicVClamp`):** `"Dynamic VClamp"`, all 12 checkboxes hidden, `100 ms` `tickDynamicVClamp`, series `"VMax"`, `"VMin"`, `"Current Position"`, axes `"Temperature"` / `"Voltage"`.

### 5.2 Exact Hardware Telemetry Fixes
- **`readIntelTjTemp()` (`get_tj_temp`, `0x9175b0`):**
  - Guards `physicalCoreLogicalIds.empty()` (`-EINVAL`, fixing `SIGFPE`).
  - Queries actual `physicalCoreLogicalIds[i]` (fixing Windows bitmask `pow(2.0, 2*i)` passed as Linux logical CPU ID).
  - Reads per-core MSR **`0x19C`** (`IA32_THERM_STATUS`) with **`(eax >> 16) & 0x7F`** (fixing package MSR `0x1B1` with `& 0xFE` which dropped bit 16 `1°C` LSB and included bit 23).
- **`readIntelAvgMinMaxFreq()` (`get_intel_avgminmax_freq`, `0x91c2d0`):**
  - Guards empty cores (`-EINVAL`) and non-positive BCLK, uses real logical CPU IDs on MSR `0x198` `(eax >> 8) & 0xFF`, and scales by actual `bclkMhz`.
- **`readIntelAvgFreq()` (`get_intel_avg_freq`, `0x914b00`):**
  - Uses actual `Rd_intel_bclk()` instead of discarding its return value and multiplying by hardcoded `100.0 MHz`, while preserving ARL/NVL `granularMinus / 100.0` per-core adjustment.
- **`evaluatePfVrmReading()` (`getpvec`, `0x915e90`):** Covers VRM codes `1` (`vrm1405` + `stop_br`), `4` (`vrm2971` + `stopec` + `stop_br`), `5` (`vrm6926`, optional `SIO_VCORE * 1.11`), `6` (`vrm132`, optional `SIO_VCORE`), `9..11` (`SIO_VCORE + VRM_PARENT`), `0x13` (`VRM_PARENT` with `get_v * 0.5`), and default `VRM_PARENT`.
- **`decodeDynamicVClampEcBank3()` (`0x926690`) & `evaluateDynamicVClampSample()` (`0x925f50`):**
  - Decodes EC Bank 3 big-endian 16-bit pairs `(even << 8) | odd` across `0x36..0x3B` at **`6.25 mV/LSB`** (AMD: VMax `0x36/37`, VMin `0x38/39`; Intel: VMax `0x38/39`, VMin `0x3a/3b`).
  - Selects `TSI0` temp on AMD or `pkgTemp` on Intel, and applies the exact **`1.11x`** multiplier to `SIO_VCORE` on Intel (`!isAmd`, unconditionally) and on AMD whenever `boardProduct` contains `"670"` (matching `handlevclamp` `0x925fa4..0x925fca` / `0x926480..0x926490`).
- **All 10 Tooltips (`formatMainWindow2Tooltip`):** Exact verbatim strings for `tooltip..tooltip8`, `tooltip9` (`"Voltage: %1\nFreq: %2 "`), and `tooltip_generic` (`"Y: %1\nX: %2 "`).

---

## 6. Modular Registry Export (`r84S07Actions()`)

`octool::core::r84S07Actions()` returns `PanelActionTable` **by value** (matching `using RegistryFn = PanelActionTable (*)();` in `gui/core/board_panel.cpp::findR8PanelAction`) and registers 6 actions under `board = "global"`:

| Board | Action Name | Editable | Model / Scope |
|---|---|:---:|---|
| `global` | `r84-s07-font-control` | `true` | `FontControlWidget` R8 point-size-only update + safe bounds |
| `global` | `r84-s07-plot-view` | `false` | `Plot_2` / `Plot_3` / `GraphicsView` / `GraphicsView2` / `Graphics_view_zoom` |
| `global` | `r84-s07-mwindow-curve` | `true` | `mwindow4`..`mwindow7` bounds, color clamp, resize dedup & curve visibility |
| `global` | `r84-s07-affinity-oc` | `true` | `affinity` thread parser + `Affinity_Thread2` `<=1850 mV` & VCore/Ratio order |
| `global` | `r84-s07-pf-monitor` | `false` | `mainwindow2` PF Monitor VRM switch & non-fatal unsupported-VRM guard |
| `global` | `r84-s07-dynamic-vclamp` | `false` | `mainwindow2` Dynamic VClamp EC bank 3 `0x36..0x3B` (`6.25 mV/LSB`) |

Wave Integrator hookup requires only 1 line in `board_panel.cpp::findR8PanelAction`, `r8_core_sources.cmake`, `r8_core_tests.cmake`, and `r8_gui.pri`.

---

## 7. Verification Summary

- **MSVC 19.44 (`/W4 /WX /EHsc /O2 /MT /FI.../test_assertions.h`):** 0 warnings, 0 errors; `r84_s07_core_test` **PASSED (8 test groups, 400 assertions)** via `run_no_popup.py`.
- **Clang 23.1.7 (`-std=c++11 -O2 -Wall -Wextra -Werror -UNDEBUG -static`):** 0 warnings, 0 errors; `r84_s07_core_test` **PASSED (8 test groups, 400 assertions)** via `run_no_popup.py` (`0` dynamic `llvm-mingw` DLL imports).
- **Mutation Verification (8 independent critical guards mutated under `.tmp-codex\dev-r84-s07\mutation\`):** `M1_font_clobber`, `M2_vcore_unclamped`, `M3_tj_msr_mask`, `M4_mwindow7_stack`, `M5_vclamp_scale`, `M6_spr_msr150_shift`, `M7_spr_pci_payload`, `M8_vclamp_intel_111` — **8/8 killed**, intact tree passes 100%.
- **Linux Qt5 GUI & ASan/UBSan CI:** 未运行，等集成/CI（本切片仅交付零 Qt 依赖的 `gui/core` + `gui/tests` + `docs/` 核心层）。

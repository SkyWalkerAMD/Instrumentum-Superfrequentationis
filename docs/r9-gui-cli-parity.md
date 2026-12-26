# OCTool R9 Full GUI & CLI Parity, Live Hardware Wiring & Deep REA Summary

- **Date**: `2026-12-26` (Asia/Tokyo, UTC+9)
- **Scope**: Complete Wave 0–Wave 3 integration of all **13 R9 Domains (`D01`–`D13`)**, **27 authoritative GUI ↔ CLI parity entries**, lazy live Linux hardware/OS-device transport adapters, original-style top `QMenuBar` routing, and Unicorn/Capstone + Ghidra 12.1.4 Deep REA ELF-parity fixes.
- **Related Documents**:
  - [Recovery Status](recovery-status.md)
  - [R8 Recovery Completion Overview](r8-recovery-completion.md)
  - [R8 Routing and Actions](r8-routing-and-actions.md)
  - [R8 Kmod 45-Function Matrix](r8-kmod-45func-matrix.md)
  - [R8 Bus & VRM Transport](r8-bus-vrm-transport.md)
  - [Headless CLI](headless-cli.md)
  - [Hardware Acceptance Checklist](hardware-acceptance.md)

---

## 1. Authoritative 13-Domain / 27-Entry GUI ↔ CLI 1:1 Parity Table

Authoritative source of truth: [`gui/core/r9_parity_catalog.h`](../gui/core/r9_parity_catalog.h) & [`gui/core/r9_parity_catalog.cpp`](../gui/core/r9_parity_catalog.cpp), queryable offline via `octool-cli r9-parity [--domain D01..D13] [--feature-id ID] [--command NAME] [--safety LEVEL] [--json]`.

| # | Domain | Feature ID | CLI Command | GUI `objectName()` | Mount Location | Write Safety | Live / Offline |
|---:|---|---|---|---|---|---|---|
| 1 | `D01` | `r9.d01.gpt_mb` | `r9-gpt-mb` | `r9D01GptMbPanel` | Tab 9 (`R8 Live Panels`) | `explicit_apply_confirm` | Live + Offline |
| 2 | `D01` | `r9.d01.nvl_mb3_i2c` | `r9-nvl-mb3-i2c` | `r9D01NvlMb3I2cPanel` | Tab 9 (`R8 Live Panels`) | `explicit_apply_confirm` | Live + Offline |
| 3 | `D01` | `r9.d01.nvl_mb3_ecsmb` | `r9-nvl-mb3-ecsmb` | `r9D01NvlMb3EcSmbPanel` | Tab 9 (`R8 Live Panels`) | `explicit_apply_confirm` | Live + Offline |
| 4 | `D01` | `r9.d01.mount_compass` | `r9-mount-compass` | `r9D01MountCompassPanel` | Tab 9 (`R8 Live Panels`) | `read_only` | Live + Offline |
| 5 | `D01` | `r9.d01.force_sensor_4zone` | `r9-force-sensor` | `r9D01ForceSensorPanel` | Tab 9 (`R8 Live Panels`) | `explicit_apply_confirm` | Live + Offline |
| 6 | `D01` | `r9.d01.dram_rgb` | `r9-dram-rgb` | `r9D01DramRgbPanel` | Tab 9 (`R8 Live Panels`) | `explicit_apply_confirm` | Live + Offline |
| 7 | `D01` | `r9.d01.am5_tuners` | `r9-am5-tuners` | `r9D01Am5TunersPanel` | Tab 9 (`R8 Live Panels`) | `explicit_apply_confirm` | Live + Offline |
| 8 | `D01` | `r9.d01.tr5_vrm0` | `r9-tr5-vrm0` | `r9D01Tr5Vrm0Panel` | Tab 9 (`R8 Live Panels`) | `explicit_apply_confirm` | Live + Offline |
| 9 | `D01` | `r9.d01.tr5_vrm1` | `r9-tr5-vrm1` | `r9D01Tr5Vrm1Panel` | Tab 9 (`R8 Live Panels`) | `explicit_apply_confirm` | Live + Offline |
| 10 | `D02` | `r9.d02.arc_monitor` | `r9-arc-monitor` | `r9D02ArcMonitorPanel` | Tab 9 (`R8 Live Panels`) | `read_only` | Live + Offline |
| 11 | `D02` | `r9.d02.cryo_cooler` | `r9-cryo-cooler` | `r9D02CryoCoolerPanel` | Tab 9 (`R8 Live Panels`) | `explicit_apply_confirm` | Live + Offline |
| 12 | `D02` | `r9.d02.serial_monitor` | `r9-serial-monitor` | `r9D02SerialMonitorPanel` | Tab 9 (`R8 Live Panels`) | `explicit_apply_confirm` | Live + Offline |
| 13 | `D02` | `r9.d02.whea_monitor` | `r9-whea-monitor` | `r9D02WheaMonitorPanel` | Tab 9 (`R8 Live Panels`) | `read_only` | Live + Offline |
| 14 | `D03` | `r9.d03.rw_debug` | `r9-rw-debug` | `r9D03RwDebugPanel` | Tab 10 (`R9 Full Suite`) | `explicit_apply_confirm` | Live + Offline |
| 15 | `D04` | `r9.d04.vrm_monitor` | `r9-vrm-monitor` | `r9D04VrmMonitorPanel` | Tab 10 (`R9 Full Suite`) | `read_only` | Live + Offline |
| 16 | `D04` | `r9.d04.board_vrm_tuning` | `r9-board-vrm` | `r9D04BoardVrmTuningPanel` | Tab 10 (`R9 Full Suite`) | `explicit_apply_confirm` | Live + Offline |
| 17 | `D05` | `r9.d05.board_eng` | `r9-board-eng` | `r9D05BoardEngPanel` | Tab 10 (`R9 Full Suite`) | `explicit_apply_confirm` | Live + Offline |
| 18 | `D05` | `r9.d05.flashec` | `r9-flashec` | `r9D05FlashEcPanel` | Tab 10 (`R9 Full Suite`) | **`hard_blocked`** (`-EPERM`) | **Offline Only** |
| 19 | `D06` | `r9.d06.amd_oc` | `r9-amd-oc` | `r9D06AmdOcPanel` | Tab 10 (`R9 Full Suite`) | `explicit_apply_confirm` | Live + Offline |
| 20 | `D07` | `r9.d07.intel_ctl` | `r9-intel-ctl` | `r9D07IntelCtlPanel` | Tab 10 (`R9 Full Suite`) | `explicit_apply_confirm` | Live + Offline |
| 21 | `D08` | `r9.d08.xoc_pm_tools` | `r9-intel-xoc-pm` | `r9D08XocPmToolsPanel` | Tab 10 (`R9 Full Suite`) | `explicit_apply_confirm` | Live + Offline |
| 22 | `D09` | `r9.d09.octvb_vf` | `r9-octvb-vf` | `r9D09OctvbVfPanel` | Tab 10 (`R9 Full Suite`) | `explicit_apply_confirm` | Live + Offline |
| 23 | `D10` | `r9.d10.ddr5_mem` | `r9-ddr5-mem` | `r9D10Ddr5MemPanel` | Tab 10 (`R9 Full Suite`) | `explicit_apply_confirm` | Live + Offline |
| 24 | `D11` | `r9.d11.ui_util` | `r9-ui-util` | `r9D11UiUtilPanel` | Tab 10 (`R9 Full Suite`) | `explicit_apply_confirm` | Live + Offline |
| 25 | `D12` | `r9.d12.db_query` | `r9-db-query` | `r9D12DbQueryPanel` | Tab 10 (`R9 Full Suite`) | `explicit_apply_confirm` | Live + Offline |
| 26 | `D12` | `r9.d12.bt_remote` | `r9-bt-remote` | `r9D12BtRemotePanel` | Tab 10 (`R9 Full Suite`) | `read_only` | Live + Offline |
| 27 | `D13` | `r9.d13.i3c_suite` | `r9-i3c` | `r9D13I3cSuitePanel` | Tab 10 (`R9 Full Suite`) | `explicit_apply_confirm` | Live + Offline |

---

## 2. MainWindow Tab 0–10 & Top `QMenuBar` Architecture

`gui/r8_panels_mount.{h,cpp}` and `gui/r9_mainwindow_menus.{h,cpp}` integrate all 27 panels into the existing Qt5 `MainWindow` without disturbing any legacy index or existing regression check:

- **Tabs `0`–`8` (100% Preserved Legacy Indices)**:
  - `0`: `Information`
  - `1`: `MSR`
  - `2`: `MMIO`
  - `3`: `PCI`
  - `4`: `AMD PStates`
  - `5`: `Intel Controls` (15 sub-tabs)
  - `6`: `AMD tuning` (`SMU / curves`, `PM telemetry`)
  - `7`: `Memory / Motherboard`
  - `8`: `AMD UMC`
- **Tab `9` (`R8 Live Panels`, `r8PanelsTabs`, 13 sub-tabs)**:
  - Mounts `D01` (9 live-wired motherboard/sensor/RGB/TR5 VRM hosts via `addR9D01Tabs`) and `D02` (4 live-wired OS-device hosts via `addR9D02Tabs`) using `makeR9PanelLiveContext(...)`.
- **Tab `10` (`R9 Full Suite`, `r9FullSuiteTabs`, 14 sub-tabs)**:
  - Mounts all 11 R8.4 domains (`D03`–`D13`): `R9D03RwDebugPanel`, `R9D04VrmMonitorPanel`, `R9D04BoardVrmTuningPanel`, `R9D05BoardEngPanel`, `R9D05FlashEcPanel`, `R9D06AmdOcPanel`, `R9D07IntelCtlPanel`, `R9D08XocPmToolsPanel`, `R9D09OctvbVfPanel`, `R9D10Ddr5MemPanel`, `R9D11UiUtilPanel`, `R9D12DbQueryPanel`, `R9D12BtRemotePanel`, and `R9D13I3cSuitePanel`.
- **Original-Style Top `QMenuBar` (`gui/r9_mainwindow_menus.{h,cpp}`)**:
  - Installs the 5 top menus (`Board Functions`, `CPU`, `Intel`, `DB Query`, `Others`) whose actions switch directly to Tabs `0`–`8` and every sub-tab in Tabs `9`–`10`.
- **Startup & Safety Invariants**:
  - **Zero hardware I/O in constructors**: No MSR/MMIO/PCI/IO/EC, `/dev/i2c-*`, `/dev/tty*`, `/sys`, or `dlopen()` calls run during `MainWindow` construction or menu switching.
  - **Zero active polling timers**: Every `QTimer` across all 27 panels starts stopped (`!isActive()`) and stops cleanly in destructor / `closeEvent()`.
  - **Zero extra Qt add-on modules**: Pure `QtCore` / `QtGui` / `QtWidgets` (Qt 5.12.8+ safe; pure `QPainter` curve widgets `R9SimpleCurveWidget`, zero `QtCharts` / `QtSerialPort` / `QtBluetooth`).
  - **Explicit write confirmation & H01 hard-block**: Every hardware-mutating GUI action is gated via `r9ConfirmHardwareWrite(...)` and every CLI write requires `--apply`; `r9-flashec` / `R9D05FlashEcPanel` permanently blocks live SPI EC flashing (`-EPERM` / exit `3`, zero hardware calls).

---

## 3. Live Hardware & Linux OS-Device Transport Layer

- **Shared Portable Core Adapter (`gui/core/r9_live_transport.{h,cpp}`)**:
  - Adapts `HardwareBackend` / `HardwareAccess` (`Space::Msr`, `Space::Memory`, `Space::Pci`, `Space::Io`, `Space::Ec` + CPUID) into `R8LowLevelBus`, `R8EcTransport`, `R8SmbusI2cTransport` (EC-SMBus, PCH/MB-SMBus, Nova Lake I2C MMIO), and `R8Clock` via `makeR9LiveTransportBundle(...)`.
- **Lazy Linux POSIX / Sysfs OS-Device Adapters (`gui/platform/linux_r9_devices.{h,cpp}`)**:
  - POSIX `termios` serial transport (`/dev/ttyUSB*`, `/dev/ttyACM*`, `/dev/ttyS*`) for `serial_mon`, `intel_cryo_cooler`, and I3C STM32 UART bridge.
  - Linux `/sys/devices/system/machinecheck` + `/sys/devices/system/edac` + `/proc/cpuinfo` WHEA/MCE fallback source.
  - Lazy `dlopen("libigcl.so")` + `/sys/class/drm/card*` Intel DRM `hwmon` fallback (zero `DT_NEEDED` on `libigcl.so`; links only standard `-ldl`, preserving CLI/GUI `check_elf.py` allowlist).
  - Lazy `/dev/i2c-*` `I2C_SMBUS` / `I2C_RDWR` adapter and `/sys/bus/pci` sysfs adapter.
  - Linux `sched_getaffinity` / `sched_setaffinity` + `/proc` process/topology adapter for D11 affinity tools.
  - Strictly lazy construction: `attachLinuxR9Devices(...)` performs **zero** `open()`, `ioctl()`, or `dlopen()` syscalls until an explicit operation executes.

---

## 4. Deep REA Audit, Elf-Parity Fixes & Firmware Analysis Summary

### 4.1 35 Unicorn/Capstone-Proven ELF Discrepancies Fixed Across Core Modules

Executable instruction-level proof harnesses (`analysis/tools/replay-r9-board-vrm.py`, `analysis/tools/replay-r9-cpu-mem.py`, `analysis/tools/replay-r9-delta46-i3c.py`) executed real x86_64 code from `octool-linux/octool` (`75c193b7`) and `dist/octool-linux.zip :: octool-linux/octool` (`44598dc8`) in Unicorn 2.1.4 + Capstone 5.0.7, uncovering and verifying fixes for **35** concrete discrepancies (12 in D01–D05, 17 in D06–D10, and 6 across Delta-46 + D13; plus removing the redundant `.lighter(108)` double-lightening in `gui/r8_unported_panels_widget.cpp:857`, fixing `-Wvexing-parse` at `gui/r8_unported_panels_widget.cpp:877`, and guarding `gui/core/r8_amd_gaps.h:435` against Qt's `#define slots` macro):

- **D01 & D04 (`r8_new_panels.cpp`, `r8_unported_panels.cpp`, `r84_s02a_board_vrm.cpp`)**: 8 bugs (`BUG-01`, `BUG-02`, `BUG-05`, `BUG-07`, `BUG-08`, `BUG-10`, `BUG-11`, `BUG-12` — 13 `ASUS_FAN_CTL` Nuvoton SIO HWM regs/bitfields, AMD FCH port `0x022D` + LDN `0x0B` CR `0x30`, `v_clamp2` vs `v_clamp3` Bank 1 `0x89` isolation preventing `0x9B` `ringdos` corruption, `vrm2940` `0xE4` manual bit + full byte `rd_ll`, `clkgen_9595` `prologue()` + 16-bit `get_button_step`, `vrm192c` trailing `0xCD` zero-flush, `DRAM_RGB::set_dark` double 24-zero flush, `warmthColor` `cvttsd2si` rounding & single `lighter(108)`).
- **D05 (`r84_s02b_board_eng.cpp`)**: 4 bugs (`BUG-03`, `BUG-04`, `BUG-06`, `BUG-09` — Nuvoton SIO SMBus Bank 0 register map, SB-RMI `0x40=0x01` trigger & `0x02` bit 1 poll bounded to `300`, PECI `EC[1, 0x38]=0` / Bank 7 `0x25` / `0x31..0x32`, `vrm132` Page 7 `0x7FF` 11-bit masking & `0.25`/`0.5`/`0.125` scaling).
- **D06 (`r84_s03_amd_oc.cpp`)**: 8 bugs (`D06-BUG-1..5` + Delta-46 `#16/#17/#18/#20/#21` — FCH BCLK backend 2 `& 0x3f` mask & 12-bit EC Bank 2 `0xC3/0xC4` double-write, FCH BCLK backends 0/1, Strix Halo TDC `*1000` fall-through `0x38->0x39/0x3a` & THM `0x37`, Zen 5 12-bit FID P-state encoding, OC-mode safe entry `Wr_ocvid` drop `1450 mV -> 1250 mV`, `on_per_ccx_oc_apply_7_clicked` Shimada dual-rail `VRM_PARENT(0x781)` `rd_ocp_warn()`, and `on_per_ccx_oc_apply_3_clicked` `0x58`/`0x18`/`0x25`).
- **D07 & D08 (`r84_s04a_intel_ctl.cpp`, `r84_s04b_xoc_pm_tools.cpp`)**: 9 bugs (`D07-BUG-1..5` + Delta-46 `#42` + `D08-BUG-1..3` — OCMB `0x8000001c`/`1d` ratio GET/SET & byte-1 fused ratio, per-core `setGranularFrequencyMinus`, OCMB `0x80000028`/`29` max voltage limit RMW, ARL PCode `0x80000022` READ + `1000 us` delay, dual-CCD NVL ring tile routing, NVL per-core P/E-core `coreTypes[i]` voltage filter, OCMB `0x80000014`/`15` bit 3 `percoreoverride_en`, `cvttsd2si` VID truncation).
- **D09, D10 & D13 (`r84_s05_octvb_vf.cpp`, `r84_s06_ddr5_mem.cpp`, `r84_s10_i3c.cpp`)**: 6 bugs (`D09-BUG-1`, `D10-BUG-1..3`, `D13-BUG-1..2` — `target_diesense::get_load_current`/`get_cooler` weighted model, JESD82-511 MSB-first `readRcdDword` byte order, JEDEC PMIC5000 `R1B[1]` `sum_current` polarity, `EC_PMIC2` Bank 1 `0x73..0x77` RMW bit preservation, `R8I3cSelectionKit` `0x98`-byte `+0x80` alignment + PID/spikeFilter mirrors, `I3C_MASTER::update_bus` `payload[9] = 0`).

### 4.2 Cloud Ghidra 12.1.4 REA Registry & Firmware Analysis Tools

- **18 GitHub Actions Ghidra 12.1.4 + `rea-agents` Studies (`analysis/tools/r9_rea_studies.py` & `analysis/tools/rea-native-study.py`)**:
  - Dual-ELF pinned profiles covering `legacy_44598dc8` (**233** verified procedures across 18 studies) and `r8_75c193b7` (**235** verified procedures across 18 studies), including **46/46** semantic delta callbacks (`25` real semantic changes, `17` pure `Ui_cpufunctions` `+0x10` offset shifts, `4` pure compiler codegen differences).
- **X870E Granite Ridge BIOS 2503 241-Word PM Pipeline Sweep (`analysis/tools/firmware-granite-pm241-sweep.py`)**:
  - Exhaustively partitioned all **301/301** common PM table export paths (all 102 NULL pointers + 21 extended accumulator slots) and resolved concrete static producers for **276/301** common words (`224/241` previously unnamed target words) plus `17/18` MP5 core rows and `11/12` MP5 CCD rows, while preserving zero fabricated physical units (`physical_unit_verified=false`, `same_boot_verified=false`, `mp5_commit_verified=false`, `physical_core_binding_verified=false`, `runtime_write_enabled=false`).
- **WRX90E BIOS 1405 8051 5-Bank Deep Analyzer (`analysis/tools/firmware-wrx90-8051-deep.py`)**:
  - Deterministic 5-bank (`Bank 1/4/5/6/7` + Common) 256-opcode 8051 disassembler, SFR census, `?C?CCASE` decoder, and Ghidra SLEIGH golden-verified (`28` sites) tooling ready for BIOS 1405 input supply without fabricating MCU pinouts, oscillator frequencies, or physical transfer units.

---

## 5. Honest Verification Scope & Physical Hardware Boundaries

- **Verified Offline / Cross-Toolchain (Local Wave 3)**:
  - Portable C++11 Core CTest: **MSVC 19.44 Release (`/W4 /WX`) 136/136 PASS** and **Static Clang 23.1.7 (`-static -O2 -DNDEBUG -Wall -Wextra -Werror`) 136/136 PASS (`bad_dynamic=0`)**.
  - R9 CLI Test Suite (Static Clang `-static -O2 -DNDEBUG -Wall -Wextra -Werror`): **14/14 PASS** (`r9_d01_cli_test`–`r9_d13_cli_test` + `r9_parity_gate_test`, verifying 27/27 commands, zero factory calls on `--help`, and H01 `r9-flashec` `-EPERM` hard-block).
  - Linux x86_64 glibc 2.28 (`zig c++ -target x86_64-linux-gnu.2.28 -std=c++11 -O2 -DNDEBUG -Wall -Wextra -Werror`): **37/37** CLI/OS-device/test TUs PASS + **17/17** R8/R9 GUI widget/mount/menu TUs PASS (strict Qt 5.12 LP64 stubs, 0 warnings / 0 errors).
  - All **13/13** Repo & Deep REA Gate scripts (`inventory-r8-linux.py --check`, `check-r7-coverage.py --check`, `validate-local.py`, all 3 Unicorn/Capstone replay harnesses in both `--selftest` and `--elf` modes, both firmware sweep selftests, and `r9_rea_studies.py --verify-elf` on both pinned ELFs) PASS.
- **Pending Cloud CI (`未运行，等 CI`)**:
  - Real Linux Qt 5.12.8 / static Qt 5.15.18 `gui-regression` runtime execution (including `r9MountedWindowParityAndMenus`), 11-distro `headless-cli` & `portability` matrix packaging (`deb`/`rpm`), QEMU kernel module boot, and cloud Ghidra 12.1.4 `rea-native-study.yml` dispatch run after user push.
- **Unverified Physical Hardware Boundaries (Strictly Preserved)**:
  - Zero real physical motherboard, VRM, EC, SMU, PCIe, DDR5 SPD/PMIC/CKD/RCD, I3C STM32, serial, Cryo Cooler, or Intel ARC GPU hardware writes or measurements were performed.
  - Live SPI EC flashing (`r9-flashec` / `R9D05FlashEcPanel`) remains permanently hard-blocked (`-EPERM`).
  - X870E Granite Ridge honesty invariants (`same_boot_verified=false`, `mp5_commit_verified=false`, `physical_core_binding_verified=false`, `physical_unit_verified=false`, `runtime_write_enabled=false`) and WRX90E BIOS 1405 external hardware unknowns remain strictly intact.

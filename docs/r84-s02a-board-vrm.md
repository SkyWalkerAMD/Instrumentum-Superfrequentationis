# OCTool R8.4-S02a — Visible Board / VRM / Clamp / DOS / Fan / Extended-MB Core

## 1. Scope & Disjoint Module Layout

`R8.4-S02a` implements the strict C++11, Qt-free, OS-header-free hardware protocol and panel core for all **28 visible Board / VRM / Clamp / DOS / Fan / Extended-MB classes**, **11 `MainWindow` launch dispatchers**, and companion hardware helpers recovered from the Linux ELF (`75c193b7` vs `44598dc8`).

- **Core Header:** `gui/core/r84_s02a_board_vrm.h`
- **Core Implementation:** `gui/core/r84_s02a_board_vrm.cpp`
- **Unit & Mutation Tests:** `gui/tests/r84_s02a_core_test.cpp`
- **Registry Export:** `octool::core::PanelActionTable octool::core::r84S02aActions();` (by-value matching `board_panel.cpp::findR8PanelAction`, 23 actions matching `gui/core/board_panel_registry.h`)
- **Transport Dependency:** Pure abstract interfaces in `gui/core/r8_hw_transport.h` (`R8LowLevelBus`, `R8EcTransport`, `R8EcArbitrationGuard`, `R8SmbusI2cTransport`, `R8VrmController`, `R8Clock`).

## 2. Dual Execution Policy (`S02aExecMode`)

Every safety-sensitive helper accepts `S02aExecMode` (default `SafeHardwareWrite`):

- **`S02aExecMode::SafeHardwareWrite` (Default / Live Product):** Enforces strict input/range validation, RAII EC and Super-I/O arbitration (`R8EcArbitrationGuard`, `SioExtendedFuncGuard`), bounded waits via `R8Clock`, zero detached threads, zero `exit(0)` aborts, and fixes all verified legacy ELF defects (`LQ-C1-01..LQ-C6-02`).
- **`S02aExecMode::FaithfulElfReplay` (Offline Parity Only):** Reproduces verified legacy ELF register quirks and emits audit tags (`S02aStatus::quirksTriggered`) for offline differential tests without ever terminating the process or spawning detached threads.

## 3. 6-Cluster Coverage & Protocol Summary (28 Classes)

### Cluster 1 — Raw VRM Telemetry Views (10 Classes, Strictly Read-Only)
Classes: `vrmread`, `vrm1_Reader_Thread`, `vrmread_am5`, `am5vrm_Reader_Thread`, `vrmread_free`, `vrm_free_Reader_Thread`, `vrm_free_Reader_Thread2`, `vrmread_free_ecram`, `vrm_free_ecram_Reader_Thread`, `vrmzenith`; helpers `ADL_VRM_ECRAM` and `VRM_ECRAM`.

- **Write-Hazard Policy:** Every Cluster 1 action in `r84S02aActions()` sets `editable = false`, and both the view APIs (`attemptWrite()`) and capture decoders reject any edit/write request with **`-EPERM`** and zero hardware bus writes.
- **`ADL_VRM_ECRAM`:** Enables EC Bank 4 telemetry (`EC[4,0] = (old & 0xfc) | 0x02`, `EC[4,2] = 0`), reads BE u16 `Vout` (`0x1b..0x1c`), `Iout` (`0x19..0x1a`), `Pout` (`0x1d..0x1e`), u8 `Temp` (`0x18`), and synthesizes `Vin = 12000 mV`, `Pin = Pout / 0.9`, `Iin = Pin / 12.0`.
- **`VRM_ECRAM`:** Selects `EC[4,2] = railIndex` and reads 4 BE u16 channels including 16-bit `Temp` (`0x17..0x18`), with `hasInputMetrics = false`.
- **Lifecycle Hardening:** Replaces `exit(0)` on `checkvrm() == 0` with `-ENODEV` (`LQ-C1-01`), replaces `QThread::terminate()` and infinite `usleep(1)` close spins with cooperative bounded waits via `R8Clock` (`LQ-C1-02`, `LQ-C1-06`), eliminates double-allocated leaked timers (`LQ-C1-03`), fixes `vrmread_am5` disconnect signature (`LQ-C1-04`), eliminates all 6 unsynchronized file-scope static vectors in `vrmread_free` (`LQ-C1-05`), and removes `processEvents()` re-entrancy in `vrmzenith` (`LQ-C1-07`).

### Cluster 2 — ASUS VRM, V-Clamp 2/3 & VLatch (4 Classes + `vrm1103`)
Classes: `asusvrm`, `v_clamp2`, `v_clamp3`, `vlatch`; helper `vrm1103`.

- **`vrm1103` (EC-SMBus `0x74` DRAM AB / `0x76` DRAM CD):** Sets `0x27 |= 0x08`, `0x28 |= 0x02`; splits `<= 1520 mV` (`0x15 = (mV - 245)/5`, `0x07 = 0`) vs `> 1520 mV` (`0x15 = 0xff`, `0x07 = min(mV - 1520, 700)/5`); `disableOcp` sets `0x25 |= 0x3c`. Rejects `< 245 mV` or `> 2220 mV` with `-ERANGE` in Safe mode (`LQ-C2-01`).
- **`asusvrm`:** Refuses `exit(0)` on `checkvrm() == 0`, applies `Z890+APEX -> 0x78a` and `AYW OC -> 0x904` overrides, gates Zenith controls on `"ZENIT"`, and supports AMD `vrm1405` (`(mV - 5)/6.25`), X299 (`mV * 12.8`), ENCORE (`(mV - 500)/10 + 1`), direct `R8VrmController`, Loadline, and Disable OCP.
- **`v_clamp2` (`6.25 mV/LSB`):** Handles AMD Bank 3 (`0x36/0x38/0x3a` + `SIO(4,0x09)` `TSI0`) vs Intel Bank 3 (`0x38/0x3a` + MSR `0x1a2`/`0x19c`), static enable `EC[0,0xd6]` bit 5, Bank 1 dynamic tables (`base = 0x00` ADL / `0x12` others), linear interpolation, and `"No Temp Delta!"` guard.
- **`v_clamp3` (ARL `0.25 mV/LSB` Bank 1):** Hides 9 legacy controls, activates 1000 ms polling (`LQ-C2-02`), checks both `lineEdit` (VMin) and `lineEdit_2` (VMax), and returns early with `-EINVAL` / `"Nothing to Write!"` on empty inputs without falling through into `"Applied!"` (`LQ-C2-03`).
- **`vlatch` (`EC[1, 0x64..0x68]`):** Zeroes `0x65..0x68` before arming `0x64 = 1`, clamps `pkToPk = 0` when `vmax < vmin` (`LQ-C2-04`), and disarms `EC[1,0x64] = 0` on close (`LQ-C2-05`).

### Cluster 3 — DOS & Dynamic EDC (4 Classes)
Classes: `dos`, `heavy_dos`, `ringdos`, `dyn_edc`.

- **`dos`:** EC Bank 1 `0x80` (Current), `0x83` (Temp), `0x81` (Hyst), commit strobe `0x82 = 1`.
- **`heavy_dos`:** Pre-clears `EC[2,0x4a] = 0`, `EC[1,0x7f] = 0`, `EC[1,0x80] = 0` prior to writing BE u16 Current, Temp, Hyst, `0x82 = 0`, `0x87` bit 0 (Dynamic CO), and VRM OCP warn.
- **`ringdos`:** EC Bank 1 `0x98..0xa0` with exact `"default"` sentinels (skip `0x98` write, Low Ratio `42`, High Ratio `47`, Sleep Threads `eCores + (ht ? pThreads : pThreads/2)`, Low/High mV `0`).
- **`dyn_edc`:** 3-slot (`0..2`) `EC[1, 0xc1..0xd5]`, `65000` (`0xfde8`) unused threshold sentinel, Action `0x0a` `±224` (`±0xe0`) signed offset encoding, live `Current Level: N / N/A`, and clean timer stop on close (`LQ-C3-01`).

### Cluster 4 — Fan Control Subsystem (2 Classes + `SIO` + `ASUS_FAN_CTL`)
Classes: `fan_control`, `fan_control_Working_Thread`; helpers `SIO`, `ASUS_FAN_CTL`.

- **Nuvoton `SIO`:** Probes AMD FCH `1022:14b5`/`1022:14d8`, resolves LDN `0x0b` HWM base `(hi << 8) | ((lo + 5) & 0xff)`, validates Nuvoton Vendor ID low byte `SIO(0, 0x4f) == 0xa3`. `SioExtendedFuncGuard` guarantees `exit_ef(0xaa)` on every transaction including `sioReadData` (`LQ-C4-01`).
- **`ASUS_FAN_CTL` 7-Channel Map:** Channels `0..6` across banks `{0x01, 0x02, 0x03, 0x08, 0x09, 0x0a, 0x0b}` and Bank 4 BE u16 RPM registers `{0xc0, 0xc2, 0xc4, 0xc6, 0xc8, 0xca, 0xce}` (note `0xcc` skipped on channel 6 `W_PUMP+2`).
  - Fixes `set_fan_mode` writing to `(bank, 0x02)` instead of corrupting `(bank, 0x1f)` (`LQ-C4-02`).
  - Fixes `set_temperature_comparator` applying `& 0xfe` so comparator bit 0 can be cleanly disabled (`LQ-C4-03`).
- **`.fan` Profile Codec & Session:** Strict 7×24 integer CSV serializer/parser (`-EINVAL` / `"Profile Error"` on malformed row/column counts), 125 °C temperature clamping, sorted curve construction with critical-duty override, and per-instance cooperative `FanControlSession` (`LQ-C4-04`).

### Cluster 5 — Intel Extended MB Panels (6 Classes + `vrm2940`)
Classes: `adl_mb`, `arl_mb`, `nvl_mb`, `nvl_mb2`, `nvl_tuners`, `nvl_vrm_module`; helper `vrm2940`.

- **Shared 7-Bit Sign-Magnitude DAC Codec:** Clamps magnitude `<= 127` in Safe mode to prevent bit-7 polarity flips (`LQ-C5-05`), supporting both normal (`bit7=1` negative) and inverted (`bit7=1` positive) rails.
- **`adl_mb` & `vrm2940`:** Supports `vrm2940` `0xe4` bit-5 `5 mV` (`245 + 5*vid`, max `1520 mV`) vs `10 mV` (`190 + 10*vid`, max `2740 mV`) VID scaling with range guard, LL LUT (`1..8`), OCP1 (`[6:0]`), MAXIMUS/STRIX vs PRIME/PRO rail routing (including PRIME/PRO inverted `V1P8 (0x2a, 2)` and `vrm1103` VDDQ).
- **`arl_mb`:** 3× `R8VrmController` (`0x78a`/`0x78b`/`0xb7d`) + 8 EC-SMB rails; fixes `1.8V_SOC` writing `(0x20, 3)` instead of clobbering `MC Volt (0x20, 1)` (`LQ-C5-06`).
- **`nvl_mb` (ONLY S02a Class Changed in New Linux ELF `75c193b7`):**
  - `checkvrm() == 0x16` probe selects Page 1 on `0x40` and checks `word(0x40, 0x39) == 0x8469` to hide the 6 quiet-rail widgets (`label_24`, `label_25`, `label_37`, `label_38`, `lineEdit_18`, `lineEdit_12`), wrapped in **`R8EcArbitrationGuard`** so `startEc()` always runs and `resumeError` is never masked (`LQ-C5-01`).
  - `applyNvlMbVcore` clamps `<= 2400 mV` and immediately emits **`vrm1356::wr_svid_cmd(0, 0x33, 0)`** when targeting `vrm1356`.
  - Cascaded `1.8V_SOC` (`(0x20, 3)` + `(0x22, 2)`, up to `3400 mV`): fixes `.vro` Load writing `(0x22, 2)` instead of clobbering `1.25V (0x24, 3)` (`LQ-C5-02`) and zeroes `(0x22, 2)` whenever `targetMv <= 2900` (`LQ-C5-03`).
  - 14-row `.vro` codec rejecting truncated files with `-EINVAL`.
- **`nvl_mb2` (Unchanged in New ELF; Never Calls `wr_svid_cmd`):** Fixes `VCCSA` routing to `wr_vcore3` instead of duplicate `wr_vcore2` (`LQ-C5-04`), clamps `1.8V_SOC` `<= 3070 mV` (`0x7f`) instead of `0xa0` polarity flip (`LQ-C5-05`), and implements the 11-row `.vro` codec.
- **`nvl_tuners` & `nvl_vrm_module`:** Implements `EC[2,0x58]=0x0f -> 0x5c -> 0x00` bracket (guaranteed lock restore even on error), inverted-sign VBoost offsets (`(0x26,1)`, `(0x26,2)`, `(0x20,2)`), and `vrm1356` PMBus `0x2b`/`0x24` + MFR `0xcd` subcommands (`0x701` Gamer LL `raw * 5 / 256`, `0x101` IOut Scale, `0x201` Temp Scale, `0x501` Slew Up/Down).

### Cluster 6 — AM5 Extended MB Panels (2 Classes + `clkgen_9595`)
Classes: `am5_mb3`, `am5_mb4`; helper `clkgen_9595`.

- **`am5_mb3`:** EC Bank 4 rail mux (`0..3`), `3.90625 mV/LSB` MC Volt, `6.25 mV/LSB` TMC (`EC[3, 0x6e..0x6f]`), alternate-board `EC[0,0x28]` toggle with guaranteed restore, `0xd2` probe visibility, and Scratch0/1 (`0x4d43`/`0x4243`) sync.
- **`am5_mb4`:** `vrm2308` + `0xe58` + FCH SMBus (`MC Volt` `0x5a` cap, `1.8VPLL` `0x64` cap). Both `am5_mb3` and `am5_mb4` fix `lineEdit_22` (VMisc Offset) checking `lineEdit_3` (VMisc) instead of `lineEdit_2` (VSOC) (`LQ-C6-01`).
- **`clkgen_9595`:** Slave `0xd2` BE16 framing on `(0xd0, 0xd2)`, `prologue()`, `5000.0f / div` frequency readback (`div == 0 -> 5000.0f`), radix-256 `updateFodiv`, button-step PPM, and synchronous bounded wait (`abs(prev - target) * 26.2 ms`) via `R8Clock::delayUs()` — completely eliminating the detached `std::thread` UAF (`LQ-C6-02`).

## 4. `r84S02aActions()` Registry Table (23 Actions)

| `board` | `name` | `editable` | Target Classes |
|---|---|---|---|
| `global` | `vrmread` | `false` | `vrmread`, `vrm1_Reader_Thread`, `ADL_VRM_ECRAM` |
| `global` | `vrmread-am5` | `false` | `vrmread_am5`, `am5vrm_Reader_Thread` |
| `global` | `vrmread-free` | `false` | `vrmread_free`, `vrm_free_Reader_Thread`, `vrm_free_Reader_Thread2` |
| `global` | `vrmread-free-ecram` | `false` | `vrmread_free_ecram`, `vrm_free_ecram_Reader_Thread`, `VRM_ECRAM` |
| `global` | `vrmzenith` | `false` | `vrmzenith` |
| `global` | `asusvrm` | `true` | `asusvrm`, `vrm1103` |
| `global` | `v-clamp2` | `true` | `v_clamp2` |
| `arl` | `v-clamp3` | `true` | `v_clamp3` |
| `global` | `vlatch-read` | `false` | `vlatch` (read-only telemetry) |
| `global` | `vlatch-control` | `true` | `vlatch` (Start/Stop control) |
| `global` | `dos` | `true` | `dos` |
| `global` | `heavy-dos` | `true` | `heavy_dos` |
| `global` | `ringdos` | `true` | `ringdos` |
| `global` | `dyn-edc` | `true` | `dyn_edc` |
| `global` | `fan-control` | `true` | `fan_control`, `fan_control_Working_Thread`, `ASUS_FAN_CTL`, `SIO` |
| `z790` | `adl-mb` | `true` | `adl_mb`, `vrm2940`, `vrm1103` |
| `arl` | `arl-mb` | `true` | `arl_mb` |
| `nvl` | `nvl-mb` | `true` | `nvl_mb` |
| `nvl` | `nvl-mb2` | `true` | `nvl_mb2` |
| `nvl` | `nvl-tuners` | `true` | `nvl_tuners` |
| `nvl` | `nvl-vrm-module` | `true` | `nvl_vrm_module` |
| `x870e` | `am5-mb3` | `true` | `am5_mb3` |
| `x870e` | `am5-mb4` | `true` | `am5_mb4`, `clkgen_9595` |

## 5. Verification Status

| Toolchain / Check | Flags | Status |
|---|---|---|
| MSVC 19.44.35230 (x64) | `/W4 /WX /MT /FIgui/tests/test_assertions.h` | **PASS** — 0 warnings, 10/10 test suites passed via `run_no_popup.py` |
| Clang 23.1.7 (`llvm-mingw`) | `-std=c++11 -Wall -Wextra -Werror -UNDEBUG -static -pthread` | **PASS** — 0 warnings, 10/10 test suites passed via `run_no_popup.py`; PE import audit confirmed zero non-system runtime DLLs |
| Linux ASan + UBSan | `-fsanitize=address,undefined` | 未运行，等 CI / Wave Integrator |

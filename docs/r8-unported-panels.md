# OCTool R8.3b — 8 Unported Functional Bodies (6 Shared Panels + 2 TRX50 Companion Panels)

This document records the durable clean-room design, hardware wire protocols, original ELF bug fixes, Qt5 widget bindings, offline capture registry, and cross-compiler / Linux Qt5 verification for all 8 unported functional bodies recovered in R8.3b.

## 1. Module Layout & Ownership

| Layer | File | Purpose |
|---|---|---|
| Portable C++11 Core Header | `gui/core/r8_unported_panels.h` | Pure C++11 (`-std=c++11`, zero Qt/OS headers) models, transport seams, controllers, and `r8UnportedActions()` declaration |
| Portable C++11 Core Impl | `gui/core/r8_unported_panels.cpp` | Implementations of all 8 bodies + 17 `PanelAction` offline JSON capture decoders |
| Core Unit Test | `gui/tests/r8_unported_panels_core_test.cpp` | 9 scenario groups (all 8 bodies + all 17 registry actions, positive + negative/hazard-guard paths) |
| Qt5 GUI Widgets | `gui/r8_unported_panels_widget.{h,cpp}` | Clean Qt5 widgets for all 8 panels (`R8ArcMonitorWidget`, `R8CryoCoolerWidget`, `R8DramRgbWidget`, `R8SerialMonWidget`, `R8WheaMonitorWidget`, `R8ForceSensorCompatWidget`, `R8Am5TunersWidget`, `R8Am5VrmModuleWidget`) |
| Standalone Qt5 Test | `gui/tests/r8_unported_panels_gui_test.{pro,cpp}` | Standalone Qt 5.15 Test suite (`QTest`) runnable under both `offscreen` and `Xvfb` + `xcb` |

### Registry Hookup Signature (`gui/core/board_panel_registry.h`)

```cpp
namespace octool { namespace core {
octool::core::PanelActionTable r8UnportedActions();
} }
```

All 17 registered actions in `r8UnportedActions()`:

| # | `board` | `action` | `editable` | Target Body |
|---:|---|---|---:|---|
| 1 | `global` | `arc-monitor-refresh` | `false` | Body 1: `arc_pm0` |
| 2 | `global` | `cryo-cooler-poll` | `false` | Body 2: `intel_cryo_cooler` |
| 3 | `global` | `cryo-cooler-apply` | `true` | Body 2: `intel_cryo_cooler` |
| 4 | `global` | `dram-rgb-probe` | `false` | Body 3: `dimm_rgb` |
| 5 | `global` | `dram-rgb-apply` | `true` | Body 3: `dimm_rgb` |
| 6 | `global` | `serial-mon-record` | `true` | Body 4: `serial_mon` (`Record`) |
| 7 | `global` | `serial-mon-svi-decode` | `true` | Body 4: `serial_mon` (`SVI Decode`) |
| 8 | `global` | `serial-mon-slew-rate` | `true` | Body 4: `serial_mon` (`Slew Rate`) |
| 9 | `global` | `whea-monitor-parse` | `false` | Body 5: `whea_monitor` |
| 10 | `global` | `force-sensor-compat-dispatch` | `false` | Body 6: Force Sensor edition routing |
| 11 | `global` | `force-sensor-legacy-poll` | `false` | Body 6: Old 4-corner `PressureChartWidget` |
| 12 | `global` | `force-sensor-legacy-led` | `true` | Body 6: Old EC page 1 `0xA0` LED mode (rejected on `linux-r8`) |
| 13 | `trx50` | `am5-tuners-refresh` | `false` | Body 7: TRX50 `am5_tuners` |
| 14 | `trx50` | `am5-tuners-apply` | `true` | Body 7: TRX50 `am5_tuners` |
| 15 | `trx50` | `am5-vrm-refresh` | `false` | Body 8: TRX50 `am5_vrm_module` + `vrm192c` |
| 16 | `trx50` | `am5-vrm-apply-vcore` | `true` | Body 8: TRX50 `am5_vrm_module` VCore (page 0) |
| 17 | `trx50` | `am5-vrm-apply-vsoc` | `true` | Body 8: TRX50 `am5_vrm_module` VSOC (page 1) |

---

## 2. Detailed Design & Original ELF Bug Fixes Across All 8 Bodies

### 2.1 Body 1 — `arc_pm0` (`"ARC Monitor"`, `sizeof=0x268`)
- **Backend Seam:** `R8IgclBackend` (`init`, `enumerateAdapters`, `setOverclockWaiver`, `readTelemetrySample`, `close`).
- **Telemetry & Power Math:** Computes instantaneous GPU and VRAM power (`computeGpuPowerW` / `computeVramPowerW`) from consecutive energy counter deltas `(E1 - E0) / dt_s`. Clamps first sample, `dt <= 0`, and counter wraps to `0.0 W` (zero `NaN`/`Inf`). Formats all 8 monospace sections (Power Banner, 148-char `=` bar, Frequency Domains, Memory Modules with `DDR..GDDR7` type decoder, Engine Groups, Power Domains, Temperature Sensors, Fans) and renders `"N/A"` for unavailable sub-domains.
- **Original Hazards Fixed:**
  1. **Process-kill bug (`exit(0)` on `ctlInit == 0x40000026`):** Never calls `exit(0)`. Returns `-ENODEV` with `status = "igcl_load_error"` / `"no_device"`, `processExitAvoided = true`, and displays non-fatal `"No Device!"` feedback.
  2. **Resource leak:** Stops the 500 ms timer in `closeEvent` and guarantees idempotent `ctlClose()` via `backend->close()`.

### 2.2 Body 2 — `intel_cryo_cooler` + `INTEL_CRYO_COOLER` (`"Cryo Cooler"`, `sizeof=0xf8`, embedded `0xb0`)
- **Wire Protocol:** 8-byte framed binary protocol (`tx[0]=0xAA`, `tx[1]=cmd` in `0x00..0x24`, `tx[2..5]=LE32 payload`, `tx[6..7]=LE16 CRC16-CCITT` poly `0x1021` init `0x0000`). RX validates `rx[0]==0xAA` and (for `cmd != 0x00`) `rx[1]==(cmd + 0x7F) & 0xFF`.
- **CRC16 Modes:** `R8CryoCrcMode::SafeUnsigned` (clean 16-bit unsigned CRC) and `R8CryoCrcMode::LegacySignedCharQuirk` (reproduces original x86 `movsx` + `shl 8` 32-bit sign-extension in UBSan-clean unsigned `uint32_t` arithmetic, exposing the raw 32-bit accumulator for verification).
- **Formulas & Telemetry:**
  - `TEC Voltage = (payload & 0xFF) / 21.1` (`0x23`)
  - `TEC Current = (payload & 0xFF) / 4.6545` (`0x24`)
  - `FW Version = "<major>.<03u minor>"` from `payload[7:0]` / `payload[15:8]` (`0x0A`)
  - All 16 telemetry fields + all 18 heartbeat bit flags (`0x00`, bits `0..17`, `"true"` / `"false"`).
- **3 Operating Modes:**
  1. `Real-time Telemetry` (`checkBox`, 500 ms monitor timer)
  2. `Enable Cryo` (`checkBox_2`, writes PID `100.0/1.0/0.0` vs `0.0/0.0/0.0` + 2000 ms heartbeat timer)
  3. `Unregulated` (`checkBox_3`, evaluated on `Apply Settings` click matching raw ELF `0x8573e7`, sends exact 9-command preset `-30.0, 100.0, 1.0, 0.0, 0, -50.0, 1.0, 0, 255`).
- **Original Hazard Fixed:** Eliminates the Linux immediate `SIGSEGV` caused by uninitialized `usb_recorder*` at `[this+0x38]` — absent/null transport returns `-ENODEV` safely and disables active controls.

### 2.3 Body 3 — `dimm_rgb` + `DRAM_RGB` (`"DRAM RGB"`, `sizeof=0xb0`)
- **SMBus Probe:** Uses `R8SmbusI2cTransport` + `R8Clock` to probe SPD `0xA0..0xAE` (`Hit`/`Miss`/`BusError` — fails closed on `BusError` with 0 writes) and ENE Aura controller `rgb_addr = spd | 0x40` (`0xE0..0xEE`) via `writeWord(rgb, 0x00, 0xA180)` -> `100 us` -> SendByte `0x81` -> `100 us` -> `readByte(rgb, 0x01)`. Empty slot list surfaces `"Not Supported!"`.
- **ENE Direct-Mode Sequence & Wire Order:**
  - Preamble: `writeByte(addr, 0x0B, 0x00)` + SendByte `0x80`
  - Step A: `writeWord(rgb, 0x00, 0x0081)` + 24× `0x00`
  - Step B: `writeWord(rgb, 0x00, 0x2080)` + `[0x01, 14×0x00, 0x01]`
  - Step C (non-Dark): `writeWord(rgb, 0x00, 0x0081)` + 8 LEDs × 3 bytes in **`R, B, G`** order!
  - Fast continuation (`applyLedArray(..., true)`): directly writes `0x0081` + 24 `(R, B, G)` bytes.
- **4 Modes:** `Dark`, `Static`, `Static Pulsate`, `Running Random` (deterministic xorshift32 stepping for offline tests).
- **Original Hazards Fixed:**
  1. **Slot-index preamble & combo label quirk:** `R8DramRgbPreambleMode::SafeControllerAddress` addresses the actual controller (`rgbAddr`, label `"Dimm e0"`) while `LegacySlotIndexQuirk` reproduces original ELF `0, 1, ...` (`"Dimm 0"`) for replay verification.
  2. **Empty `closeEvent` (`0x7e65c0`):** Stops animation timer/controller cleanly on close and on mid-write SMBus errors.

### 2.4 Body 4 — `serial_mon` + `usb_recorder` + `svi_decoder` (`"Serial"`, `sizeof=0x228`)
- **Empty Port Safety:** Empty COM list initializes `activePortIndex = 0xFF` safely with default `TX Baud = 2000000`, `RX Baud = 8000000`. Non-numeric or zero baud inputs are rejected with `-EINVAL`.
- **3 Apply Modes:**
  1. `Record`: Captures `packSize = 210000` samples and formats `record.csv` (`val,\n`), reporting `"record.csv Saved!"`.
  2. `SVI Decode`: Bounds-checked rising-clock SVI bitstream parser producing `debug_message.txt` and `Svi_Results.csv` (`"svi_d Saved!"`). Empty/invalid `decode.csv` returns `-ENODATA` instead of throwing `std::out_of_range`.
  3. `Slew Rate`: Captures `packSize = 180000` bytes, requires `>= 2` bytes (`-ENODATA` otherwise — fixing original `size - 2` underflow `std::out_of_range`), decodes LE16 words at `440 ns` intervals (`"Slew Rate"`, `"Time in ns"`, `"Voltage"`).
- **Shutdown Fix:** `closeEvent` stops both timers and disconnects all signals including `lineEdit_3` (TX Baud).

### 2.5 Body 5 — `whea_monitor` (`"WHEA Monitor"`, `sizeof=0x1e0`)
- **Event Parsing & Boot Partitioning:** Locates the latest `EventID == 12` boot `SystemTime='YYYY-MM-DDTHH:MM:SS.ssssZ'`, parses `Microsoft-Windows-WHEA-Logger` records (`'ApicId'>`, `Execution ProcessID`), resolves `ApicId -> Thread` (fallback `-1`) and `PID -> Name` (fallback `"Unknown (<pid>)"`), retains up to **3** deduplicated Previous Boot records, retains up to **10** most recent Current Boot records while tracking the **exact total count** (`Total WHEA Errors this boot: <N>`), and counts/skips malformed XML lines cleanly.
- **Original Hazard Fixed:** Never calls `date_str.at(0)` on an empty string when Windows EVTX logs are absent on Linux; supports optional Linux MCE fallback (`fetchLinuxMceFallback`) or clean `"no_boot_event"` status.

### 2.6 Body 6 — Force Sensor Compatibility Summary & Dispatch (`sizeof=0xd0`)
- **Clean Edition Dispatch (`r8ForceSensorDispatch`):**
  - `LegacyLinuxElf` (visibility: baseboard contains `"EDITION 20"`): `PressureChartWidget`, `"Mounting Pressure"`, `800×600`, 4 zones (`NW, NE, SW, SE`), EC Page 3 2-byte BE (`0x00, 0x02, 0x0C, 0x26`), exact unclamped quadratic polynomial (`5097855930341LL` verified constant, clamped `2400..3200 mV`), EC Page 1 `0xA0` LED mode (`0..3`), `300 ms` poll, `24/64` warmth breakpoints, guide lines `100/64/44/24/5%`.
  - `LinuxElfR8` (visibility: `"Z990"` && (`"APEX"` || `"EXTREME"`)): `NVLPressureChartWidget`, `"Mount Compass"`, `1000×600`, 8 zones (`Inner_NW..Outer_SE`), EC Page 2 1-byte direct `%` (`0x0B..0x12`), LED writes rejected with `-EOPNOTSUPP` (zero EC writes), `100 ms` poll, `25/75` warmth breakpoints, guide lines `100/75/50/25/3%`.
- **Original Hazards Fixed:**
  1. **New-ELF Heap OOB Bug:** Allocates `overlayValues_` with exact size `spec.overlayVectorSize` (`8` in NVL mode, not `4`).
  2. **Rendering Fidelity:** Draws 1px solid `Qt::white` foreground guide lines and Arial 10pt Bold `Qt::white` bar labels (verified against raw ELF `Qt::GlobalColor(3)`).

### 2.7 Body 7 — TRX50 `am5_tuners` (`"AM5 Tuners"`, `sizeof=0x40`)
- **11 Signed-Magnitude Fields (`-127..+127`):**
  - Unmuxed (`EC[0,0x28]=0`): `0x28:{1,2}`, `0x24:{1,2,3}`, `0x22:{1,2,3}`
  - Muxed (`EC[0,0x28]=1` under RAII `Am5TunersMuxGuard` guaranteeing restore to `0` on error): `0x28:{1,2,3}`
  - **Signed-Magnitude Encoding (verified against ELF `0x6d8716`):** `v > 0` → `0x80 | v`, **`v == 0` → `0x00`**, `v < 0` → `-v`. Decode accepts both `0x00` and `0x80` as `0`.
- **11 EC Page 2 Checkboxes (`0x5C` / `0x5D`):**
  - 3 hidden-by-default controls (`checkBox_4`/`EC_TEST1`, `checkBox_9`/`EC_A_VSS_40`, `checkBox_10`/`ZX_BW_EC`)
  - Inverted `Raise RComp` (`checkBox_11`, `0x5D` bit 4: `0` = checked, `1` = unchecked)
  - `checkBox` (`0x5C` bit 1) side-effect: writes `EC[2,0x59] = 0x18` (else `0x10`) and clears `bit 3` (`0x08`) of `EC[2,0x5D]`
  - Unlock strobe `EC[2,0x58] = 0xFE` before committing `0x5C`/`0x59`/`0x5D` while preserving untouched bits of `0x5D`.
- **ECSMB Bounded Poll:** 51 polls × `100 us`, deterministic 1× retry at poll `#50`, returns `-ETIMEDOUT` instead of stale `EC[0,0x04]`.

### 2.8 Body 8 — TRX50 `am5_vrm_module` + `vrm192c` (`sizeof=0x248`)
- **Dual Titled Instances:** `r8Am5VrmVCore0Config()` (`"TR5 VCore0 Tuners"` @ `0x84`) and `r8Am5VrmVCore1Config()` (`"TR5 VCore1 Tuners"` @ `0x90`), default `"AM5 VRM Tuners"` @ `0x80`.
- **EC Arbitration:** Every operation wraps `stopEc()` (`EC[4,0]=0`) / `startEc()` (`EC[4,0]=2`) in `R8EcArbitrationGuard`. If `stopEc()` fails, zero ECSMB traffic occurs (`writeAttempted=false`). If `startEc()` fails, `resumeError` is surfaced as a hard error (never masked).
- **Registers & Formulas (VCore Page `0x00`, VSOC Page `0x01`):**
  - `VOUT_MODE` (`0x20`): 5-bit signed LINEAR16 exponent
  - `VMin` (`0x2B` word) & `VMax` (`0x24` word): `mV = u16 * 2^exp * 1000`
  - `Frequency` (`0x33` word): `kHz = 2 * u16 - 4096`; write `((kHz - 250) / 2) + 0x087D`
  - MPS MFR 4-byte block `0xCD` (writes `{0x01, sub, lo, hi}` followed by `{0, 0, 0, 0}` clear):
    - `sub 0x07` Gamer LL (`<= 19.98 mOhms`, clamped to `0x03FE`)
    - `sub 0x01` IOut Scale (`0..3`: `100%, 75%, 50%, 25%`)
    - `sub 0x02` Temp Scale (`0..1`: `100%, 50%`)
    - `sub 0x05` DVID Slew Up (low nibble `0..15`) / Down (high nibble `0..15`).
- **Both Original ELF Bugs Fixed:**
  1. **Bug 1 (Post-ctor address overwrite):** Target address (`0x84`/`0x90`) is passed into the constructor **before** `VOUT_MODE` calibration and initial `refresh()` (zero traffic to `0x80`).
  2. **Bug 2 (VCore slew mis-index):** `refresh()` reads VCore slew combos from sub `0x05` (`vec[0][5]`), NOT Temp Scale (`vec[0][4]`).

---

## 3. Verification Summary

- **Windows MSVC 19.44 (`/W4 /WX`, `/FItest_assertions.h`):** `r8_unported_panels.cpp` + `r8_unported_panels_core_test.cpp` compiled cleanly with **0 warnings / 0 errors**; **9/9 scenario groups (8 bodies + 17 registry actions) PASSED** via `run_no_popup.py`.
- **Windows Clang 23.1.7 (`-std=c++11 -O2 -Wall -Wextra -Werror -UNDEBUG -static -pthread`):** Compiled cleanly with **0 warnings / 0 errors**, static PE import audit verified **13 system DLLs / 0 dynamic `libunwind`/`libc++`/`libwinpthread` dependencies**; **9/9 scenario groups PASSED** via `run_no_popup.py`.
- **Ubuntu 24.04 Offline QEMU VM (`g++ 13.3.0`, `Qt 5.15.13`, isolated overlay `.tmp-codex/vm-r83-unported/`):**
  - **GCC 13.3 ASan + UBSan (`-std=c++11 -O1 -g -Wall -Wextra -Werror -UNDEBUG -fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all`, `ASAN_OPTIONS=detect_leaks=1 UBSAN_OPTIONS=halt_on_error=1`):** **0 warnings, 0 leaks, 0 UB — 9/9 scenario groups PASSED**.
  - **Qt 5.15.13 standalone GUI build (`r8_unported_panels_gui_test.pro`, `-Wall -Wextra -Werror`):** **0 warnings / 0 errors** (including clean Qt `slots` macro isolation via `dimmSlots`).
  - **`QT_QPA_PLATFORM=offscreen ./r8-unported-panels-gui-test -v1`:** **`Totals: 10 passed, 0 failed, 0 skipped, 0 blacklisted, 879ms`** (all 8 panel widgets including both `"TR5 VCore0 Tuners"` @ `0x84` & `"TR5 VCore1 Tuners"` @ `0x90` and both Legacy 4-zone & NVL 8-zone Force Sensor widgets + `grab()` paint test).
  - **`Xvfb :99` + `DISPLAY=:99 QT_QPA_PLATFORM=xcb ./r8-unported-panels-gui-test -v1`:** **`Totals: 10 passed, 0 failed, 0 skipped, 0 blacklisted, 646ms`**.
  - **VM Cleanup:** Clean ACPI/sysrq shutdown (`PID 27800` exited cleanly); read-only base image SHA-256 verified unchanged (`2b055920c22630ed6bd64555fd77e1174c4eb4ac340beb617f455644b0fe893b`).

### Deferred to CI / Target Hardware (`未运行，等 CI`)
- Live hardware execution against physical Intel Arc IGCL driver, physical Intel Cryo Cooler USB-serial device, physical ENE Aura DDR4/DDR5 SMBus controller, physical FTDI/USB-serial SVI capture jig, Windows EVTX `Microsoft-Windows-WHEA-Logger` live service, physical EC Force Sensor boards, and physical TRX50 `am5_tuners` / `am5_vrm_module` hardware.

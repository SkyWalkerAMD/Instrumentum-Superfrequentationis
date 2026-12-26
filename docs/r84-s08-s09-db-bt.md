# OCTool R8.4-S08 & R8.4-S09 Pure C++11 Core & Mockable Backends

This document records the durable clean-room C++11 architecture, mockable seams, bug fixes, and offline capture registry contracts for:

- **Slice `R8.4-S08`** — 5 hidden Intel DB Query & Silicon Evaluation classes (`diesense`, `eff_cal`, `intelvf`, `hedt_query`, `intel_client`).
- **Slice `R8.4-S09`** — 4 Bluetooth Remote Control classes (`Chat`, `ChatClient`, `ChatServer`, `RemoteSelector2`).

All core logic lives strictly in portable C++11 (`-std=c++11`, zero Qt headers, zero OS/BlueZ/termios headers):

- Header: [r84_s08_s09_db_bt.h](../gui/core/r84_s08_s09_db_bt.h)
- Implementation: [r84_s08_s09_db_bt.cpp](../gui/core/r84_s08_s09_db_bt.cpp)
- Unit & Mutation Tests: [r84_s08_s09_core_test.cpp](../gui/tests/r84_s08_s09_core_test.cpp)

---

## 1. Execution Policy & Mockable Seams

### Dual Execution Policy (`R84S08S09Policy`)

- **`R84S08S09Policy::SafeHardwareWrite`** (default): applies all 15 verified bug fixes (`S08-B1..B6`, `S09-B1..B9`), guards `intel_client` empty-mean NaN and `"Run Get First!"`, and blocks live hardware writes unless explicitly armed.
- **`R84S08S09Policy::FaithfulElfReplay`** (opt-in differential/test witness): reproduces original ELF behavioral quirks deterministically and safely (zero actual stack overflow, zero UB/uninitialized reads, zero heap overflows, zero process `exit()`).

### Pure C++11 Mockable Seams

| Seam | Header | Purpose |
|---|---|---|
| `R8LowLevelBus` / `R8EcTransport` / `R8Clock` | [r8_hw_transport.h](../gui/core/r8_hw_transport.h) | MSR `0x150`/`0x1AD`/`0x1AE`/`0x650`, EC RAM bank 0/4, and zero-wall-clock virtual timing (`16,008,000 us` in `intelvf`, `300,000 us` in `intel_client`, `500 ms` ticks in `Chat`). |
| `R8CsvFileSource` | [r84_s08_s09_db_bt.h](../gui/core/r84_s08_s09_db_bt.h) | In-memory CSV model loader for `HEDT_EQ/*.csv` and `vid.csv` writer for `hedt_query`. |
| `R8SampleSource` | [r84_s08_s09_db_bt.h](../gui/core/r84_s08_s09_db_bt.h) | Deterministic VID/current sampling seam replacing `keep1`/`keep1b`/`main_loop`/`big_loop` spin threads. |
| `R8BluetoothTransport` | [r84_s08_s09_db_bt.h](../gui/core/r84_s08_s09_db_bt.h) | Pure C++11 RFCOMM/SDP/adapter/discovery transport seam replacing Qt5Bluetooth/BlueZ D-Bus in core logic. |

---

## 2. Slice `R8.4-S08`: 5 DB Query Classes & All 6 Verified Bug Fixes (`S08-B1..B6`)

### 2.1 Class Coverage

1. **`R84DieSensePredictor` (`diesense`, `0x7e38a0`)**: empty-field defaults (`5000`, `1250`, `0.99`, `0.99`, `10`, `2`, `163.0`), verified `.rodata` coefficient vectors `c1[5]`, `c2[17]`, `c3[5]`, all 3 frequency branches (`<= 4499`, `4500..5200 && cores <= 10 && cooler <= 450`, else), `I >= 5 A` floor, and exact multi-line report output.
2. **`R84EffEvaluator` (`eff_cal`, `0x806270`)**: all 10 Intel benchmarks (`0 = Cinebench R11.5`, `1 = Cinebench R15`, `2 = Geekbench 3 Multi`, `3 = GPUPi 1B`, `4 = Pifast`, `5 = Superpi 1M`, `6 = Superpi 32M`, `7 = WPrime 32M`, `8 = WPrime 1024M`, `9 = X265 4K`) with verified ELF `.rodata` constants (including `7462.0`/`7472.0`/`7461.0` divisors, the 18-element `WPrime 1024M` table, and `/ 10.0` fractional compression in `GPUPi 1B` and `WPrime 1024M`), plus AMD vendor no-op early return.
3. **`R84IntelVfController` (`intelvf`, `0x8f90e0`)**: ADL (`get_items2`) and pre-ADL (`get_items`) 2×8.0 s + 8 ms sampling flows, EC bank 4 save/restore, `rd_ec_ll_comet` jump table (`0..8`, `CSWTCH.1093..1096` + EC-RAM ladders A/B/C), OC mailbox `0x150` save/clear/restore with bounded `RUN_BUSY` (bit 63) polling in `SafeHardwareWrite` (`-ETIMEDOUT` if stuck), RAII scope guards restoring MSR `0x1AD`/`0x650`, EC `(4,3)`, and OC mailbox domains `0`/`5`/`2`/`0x18` on any mid-loop cancel/error, and 16-point (`4000..5500 MHz`) Non-AVX and AVX (`+20 mV`) curve sweeps.
4. **`R84HedtQueryController` (`hedt_query`, `0x830470`)**: all 21 `scaler_combobox` items, exact motherboard cooler selector (`"OMEGA"` discarded, `"VII"`/`"ENCO"` -> `1`, `"PRIME"` -> `2`, `"EDITION"` -> `0`), `getOutputs`, 15-point `checkVfs` (`4000..5400 MHz`), `clearDisplays`, and `runX2999` modes `0` (Predict + `vid.csv`), `1` (ReadAndSet — gated by explicit `armedForWrite` flag, writing MSR `0x1AD` and `0x1AE` when `> 8` cores), and `2` (CheckBios ECRAM 45 audit).
5. **`R84IntelClientController` (`intel_client`, `0x83f9f0`)**: AMD rejection gate (`"Error"` / `"Not Supported!"`), 12 piecewise-linear `37x15` matrices evaluated via `r84GetOutput`, 100×2 ms `big_loop` VID sampling with RAII MSR `0x1AD` rollback on mid-loop cancel/error, `r84IntelClientSortit` arithmetic mean + `+20.0` AVX offset, `"Run Get First!"` plot guard, and 3-curve (`Non-AVX`, `AVX`, `Cache`) `mainwindow2` plot descriptor (`{3800, 5700, 400, 2000}` × 3).

All S08 float-to-integer conversions (`compressFractionByTen` via `std::trunc`, `r84ScaleLinear`, `r84GetOutput`, `diesense`, `intelvf`, `intel_client`) enforce pre-cast `std::isfinite` + double-domain `[INT_MIN, INT_MAX]` bounds/clamping (zero UBSan `float-cast-overflow`), and all editable boolean JSON controls enforce strict `"true"`/`"false"`/`"1"`/`"0"` parsing.

### 2.2 S08 Bug Fix Matrix

| Bug ID | Original ELF Fault | Clean-Room Fix (`SafeHardwareWrite`) | Mutation Verification (`FaithfulElfReplay`) |
|---|---|---|---|
| **S08-B1** | `get_scaler_390` (`0x4f0990`) recursively calls itself on ADL until stack overflow. | Returns `-ENOTSUP` with `adlRecursionGuarded = true` immediately. | Returns `-ELOOP` with `legacyAdlInfiniteRecursionWitnessed = true` (zero recursion). |
| **S08-B2** | `diesense` (`0x7e4309`) passes an empty vector to `calculate_volt_new(..., c2)`, clamping `r2` to `0` and halving mid-range `I = r1 / 2`. | Populates `poly4 = r84GetPolyX(x, 4)` (16 features matching `c2[1..16]`). | Evaluates `calculate_volt({}, c2) = c2[0]` -> clamps to `0` -> halves `I = r1 >> 1`. |
| **S08-B3** | `eff_cal` (`0x80a240`) fails to check `freq == 0` in missing-param validation -> div-by-zero / `inf` / `NaN`. | Rejects `freq == 0` (and zero cores/seconds) with `-EINVAL`, `zeroFreqGuarded = true`, `"Error"` / `"Missing Param!"`. | Returns `-EDOM` with `legacyZeroFreqUnguardedWitnessed = true` without UB. |
| **S08-B4** | `intelvf::get_items2` (`0x8fa581`) restores saved domain-5 OC mailbox to `0x80000011` instead of `0x80000511`, then overwrites `0x80000011` with domain 0 -> domain 5 permanently cleared. | Restores saved domain 5 to `0x80000511` (`domain5RestoredIntact = true`). | Writes saved domain 5 to `0x80000011` and witnesses domain-5 corruption on mock bus. |
| **S08-B5** | `intelvf` sweep (`0x8fceee`/`0x8fde12`) reads uninitialized stack int `[rsp+0xbc]` and accumulates `v_die` across 16 steps. | Zero-initializes accumulator cleanly at each frequency point (seed-independent, no runaway). | Uses deterministic `legacyUninitStackSeed` and carries `v_die` across 16 steps. |
| **S08-B6** | `hedt_query::get_outputs` (`0x833105`) omits `"HEDT_EQ/"` prefix for `cooler_R7e.csv` & `cooler_strix.csv`. | Always prepends `"HEDT_EQ/"` (`HEDT_EQ/cooler_R7e.csv`, `HEDT_EQ/cooler_strix.csv`). | Requests unprefixed path -> fails `-ENOENT` against strict CSV seam. |
| **S08-Client** | `intel_client::sortit` (`0x83ee70`) computes `0.0 / 0.0 = NaN` on empty vector; plot requires `"Run Get First!"`. | Empty vector guarded with `-ENODATA` and finite `0.0`; `requestPlot()` guards empty VID with `-EAGAIN` / `"Run Get First!"`. | Witnesses `legacyEmptyMeanNanWitnessed = true` with `-EDOM`. |

---

## 3. Slice `R8.4-S09`: 4 Bluetooth Remote Control Classes & All 9 Verified Bug Fixes (`S09-B1..B9`)

### 3.1 Protocol & SDP Contract

- **RFCOMM Service UUID**: `e8e10f95-1a70-4b27-9ccf-02010264e9c8`
- **SDP Attributes**: ServiceName `"Bt CTL"`, ServiceDescription `"Bt CTL server"`, ServiceProvider `"Bt CTL"`, ServiceClass `SerialPort (0x1101)`, ProfileVersion `0x0100`, BrowseGroup `PublicBrowseGroup (0x1002)`, ProtocolDescriptor `L2CAP (0x0100)` + `RFCOMM (0x0003, port)`.
- **No-Adapter & Discoverable Handling**: Empty adapter list falls back to null address `00:00:00:00:00:00`. `FaithfulElfReplay` reproduces the `localAdapters.size() > 2` discoverable quirk; `SafeHardwareWrite` supports configurable `discoverableOnSingleAdapter` plus `selectAdapter()`.
- **500 ms Discovery / Reconnect FSM (`R84BtRemoteSession`)**: `Idle -> Discovering -> ServiceReady -> Connecting -> Connected -> Reconnecting -> Closed`, driven deterministically via `R8Clock`.
- **Exact LE `u16` Binary Packet Codec**:
  - **Opcode `0`**: `7,724 B` (`0x1e2c`) CPU topology (`logicalCores`, `physicalCores`, `ccd/ccx`, `coreIds[512]`, `isSmt[512]`, `groupCount/socketCount`, `groupMap[512]`, `numGroups`, `pcoreMap[512]`, `ecoreMap[512]`, `isAmd`, AMD flags `[6]`, Intel flags `[5]`, `vrmPresent`, `vrmRailCount <= 19`).
  - **Opcode `1`**: `2 + N` bytes core utilization (`(eff * 255) / freq`, clamped `[0, 255]`, `0` when `freq == 0`).
  - **Opcode `2`**: `2 + 7 * N` bytes core monitor (`u16 freq`, `u8 temp`, `u16 volt`, `u16 eff_clk`).
  - **Opcode `3`**: `2 + 8 * R` bytes VRM telemetry (`u16 v`, `u16 i`, `u16 p`, `u16 t`, capped `R <= 19`).

### 3.2 S09 Bug Fix Matrix

| Bug ID | Original ELF Fault | Clean-Room Fix (`SafeHardwareWrite`) |
|---|---|---|
| **S09-B1** | `MainWindow` connects `Chat::am_closed()` directly to `QCoreApplication::quit()`, killing the whole OCTool process on closing BT window. | `R84BtRemoteSession::closePanel()` closes only the BT panel (`requestsApplicationQuit == false`); never terminates process. |
| **S09-B2** | `ChatClient::readSocket` & `ChatServer::readSocket` read up to `0xc350` (50,000 B) into undersized buffer -> heap overflow. | Enforces strict bounded frame validation (`<= kR84BtMaxSafeFrameBytes = 16,384 B`, rejecting oversized frames with `-EMSGSIZE`). |
| **S09-B3** | `ChatClient::sendMessage2` & `ChatServer::sendMessage2` copy unbounded `std::vector<char>` onto fixed stack buffer -> stack overflow. | Transmits directly from `payload.data(), payload.size()` with zero fixed stack copy (tested with 60 KB payloads). |
| **S09-B4** | `ChatServer::sendMessage3` (`0x4ff540`) hardcodes `QIODevice::write(buf, 0x4fb3)` (20,403 B) -> heap over-read. | Passes exact `(data, len)` to `R8BluetoothTransport::writeFrame` on every call. |
| **S09-B5** | `Chat::send_my_core_utilization` divides by `freq` without checking `freq == 0` -> `SIGFPE`. | Returns `0` when `freq == 0` (`zeroFreqDivGuarded = true`) and clamps to `[0, 255]`. |
| **S09-B6** | `Chat::send_my_core_monitor` masks Intel `MSR_IA32_THERM_STATUS[22:16]` with `& 0xFE` instead of `& 0x7F`. | Masks with `& 0x7F` in `SafeHardwareWrite` (preserving `& 0xFE` witness only in `FaithfulElfReplay`). |
| **S09-B7** | `ChatServer::clientDisconnected` / `readSocket` unsafe `sender()` handling on destroyed/null sockets. | Guards null/zero/unknown/re-entrant session IDs cleanly with `-EINVAL` / `-ENOENT` / `false`. |
| **S09-B8** | `RemoteSelector2::serviceDiscovered` leaks unparented `QListWidgetItem` keys in `QMap`. | Stores pure C++11 value structs (`DiscoveredEntry`) in RAII `std::vector` (`liveItemAllocations() == 0` on reset/destroy). |
| **S09-B9** | `Chat::reactOnSocketError` restarts timer without deleting the errored `ChatClient` -> leaks one `ChatClient` per error. | Stops and removes the errored `std::unique_ptr<R84BtChatClient>` immediately before re-arming the 500 ms reconnect timer. |

---

## 4. Modular Board Panel Registry Actions

Exact `PanelActionTable (*)()` exports inside `namespace octool { namespace core { ... } }` matching `gui/core/board_panel.cpp::findR8PanelAction`:

### `r84S08Actions()` (5 Actions, `board = "global"`)

| `board` | `name` | `editable` | Purpose |
|---|---|---:|---|
| `"global"` | `"r84-diesense-predict"` | `true` | Offline `diesense` capture decode & edit simulation |
| `"global"` | `"r84-eff-eval"` | `true` | Offline `eff_cal` capture decode, edit & zero-freq guard verification |
| `"global"` | `"r84-intel-vf-sample"` | `true` | Offline `intelvf` ADL/pre-ADL capture decode & domain-5 restore audit |
| `"global"` | `"r84-hedt-query"` | `true` | Offline `hedt_query` capture decode, write-arm guard & ECRAM 45 audit |
| `"global"` | `"r84-intel-client"` | `true` | Offline `intel_client` capture decode, AMD rejection & plot guard |

### `r84S09Actions()` (2 Actions, `board = "global"`)

| `board` | `name` | `editable` | Purpose |
|---|---|---:|---|
| `"global"` | `"r84-bt-session-lifecycle"` | `true` | Offline adapter/null-address/SDP/close-safety lifecycle verification |
| `"global"` | `"r84-bt-packet-codec"` | `false` | Offline opcode `0..3` binary frame size, DTS mask & rail cap verification |

---

## 5. Verification Status

- **Windows MSVC 19.44** (`/nologo /EHsc /O2 /MT /W4 /WX`, `/FIgui/tests/test_assertions.h`): `r84_s08_s09_core_test` compiled cleanly (0 warnings, 0 errors) and passed **11/11 scenario groups (534 assertions)** both standalone (`r84_s08_s09_core_test_msvc.exe`) and linked against `octool_core.lib` (`r84_s08_s09_core_test_msvc_corelib.exe`), executed via `run_no_popup.py`.
- **Windows Clang 23.1.7 (`llvm-mingw`)** (`-std=c++11 -Wall -Wextra -Werror -UNDEBUG -static -pthread`, both `-O2` linked against `liboctool_core.a` and `-O0` standalone): compiled cleanly (0 warnings, 0 errors; PE import audit confirmed 0 dynamic `libunwind.dll`/`libc++.dll`/`libwinpthread-1.dll` imports) and passed **11/11 scenario groups (534 assertions)** via `run_no_popup.py`.
- **Hygiene & Read-Only Baselines**: 0 BOM, 0 CRLF (`CR=0`), 0 non-ASCII in C++, 0 Qt/OS headers in `gui/core/`, 0 test-lab privacy hits, 7/7 relative doc links valid, `analysis/tools/inventory-r8-linux.py --check` passed (exit 0).
- **Linux ASan + UBSan & Qt5 GUI integration**: 未运行，等 CI / Wave Integrator (`board_panel.cpp`, `r8_core_sources.cmake`, `r8_core_tests.cmake`, `r8_gui.pri` hookup).

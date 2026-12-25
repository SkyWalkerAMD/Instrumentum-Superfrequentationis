# R8.3d AMD Platforms Partial-Gaps Recovery (WRX90E / TRX50 / X870E)

This document records the durable design, verified Linux R8 ELF deltas, dual-mode execution contract (`SafeHardwareWrite` vs `FaithfulElfReplay`), integrity guardrails, and offline test coverage for all **56 R7 AMD partial items** (**54 unique**, as `tr5_mb2/pushButton` and `tr5_mb2/pushButton_2` are shared by WRX90E and TRX50):

- **WRX90E (9 partial):** `tr5_mb2/pushButton`, `tr5_mb2/pushButton_2`, `rw_ecram/{lineEdit,lineEdit_2,pushButton_2}` (3× `ecram-write-ui`), and `mbec-1405/{callers,pin,selector,timer}` (4× `wrx-mbec-open`).
- **TRX50 (16 partial):** 2 shared `tr5_mb2/*` buttons + 14 `tr5_mb` fallback items (`lineEdit`, `lineEdit_2`, `lineEdit_3`, `lineEdit_4`, `lineEdit_5`, `lineEdit_7`, `lineEdit_12`, `lineEdit_17`, `lineEdit_20`, `lineEdit_21`, `lineEdit_22`, `lineEdit_23`, `checkBox`, `pushButton`, plus complete click paths `pushButton`, `pushButton_2`, and `pushButton_7`).
- **X870E (31 partial + 241 unlabelled common words):** 13 `granite-common-r7-raw` (`common/{2..11,63,270,272}`), 6 `granite-common-known-raw` (`common/{259..262,269,294}`), 8 `granite-array-raw` (`core/{0,4,12}`, `target/{0,1,2,6,8}`), and 4 `x-unknown` open boundaries (`granite/{mp5-commit,physical-core,runtime-calibration,upstream-reply}`).

Implementation files:

- Core header & implementation (strict C++11, zero Qt/OS dependencies): [`gui/core/r8_amd_gaps.h`](../gui/core/r8_amd_gaps.h), [`gui/core/r8_amd_gaps.cpp`](../gui/core/r8_amd_gaps.cpp)
- Standalone unit tests: [`gui/tests/r8_amd_gaps_core_test.cpp`](../gui/tests/r8_amd_gaps_core_test.cpp)
- Related baseline inventory: [`docs/validation/r8-linux-gaps.md`](validation/r8-linux-gaps.md)

---

## 1. Old ELF vs New Linux ELF Delta Summary

Comparison of the archived Linux ELF (`44598dc8...`) against the current Linux ELF (`75c193b7...`):

1. **Direct-Port EC Transport Refactor (`EC::Rd_ECRAM` `0x4c2a60`, `EC::Wr_ECRAM` `0x4c2b60`, `EC::wait_obf` `0x4c29a0`):**
   - `EC::Rd_ECRAM` and `EC::Wr_ECRAM` switched from `Read_ECRAM_BYTE`/`Write_ECRAM_BYTE` to direct port `0x66`/`0x62` I/O using `EC::wait_free` (`0x4c1680`) and the new `EC::wait_obf(uint8_t*)` (`0x4c29a0`).
   - Both `EC::wait_free` (IBF spin on port `0x66` bit 1) and `EC::Rd_ECRAM`'s retry loop (`0x4c2ae8..0x4c2b31`) are **unbounded/infinite** in the original ELF.
   - `R8AmdEcPortClient` implements the exact 6-write bank-select + data sequence over `R8LowLevelBus` (`r8_hw_transport.h`) while bounding every IBF wait, OBF poll, and read retry via `R8EcLimits` and returning `-ETIMEDOUT` (never spinning indefinitely and always zeroing output buffers on error).
2. **WRX90E & TRX50 Panel Slot Parity:**
   - `tr5_mb2` (`ctor`, `refresh`, `pushButton`, `pushButton_2`, 4-slot `qt_static_metacall` with `pushButton_7` still unbound on Linux), `rw_ecram` (`ctor`, `on_pushButton_2_clicked`, `refreshit`), and `tr5_mb` (`ctor`, `refresh`, `pushButton`, `pushButton_2`, `pushButton_7`) are `SAME_MASKED` between old and new ELFs.
   - `VRM_PARENT` added `vrm2825` (`0xb09`) and `vrm3701` (`0xe75`) arms only; the `vrm192c` (`0x781`), `vrm1929` (`0x789`), and `vrm1928` (`0x40`) paths are semantically unchanged.
   - Zero new MBEC/1405 code or strings exist in the new ELF (`label_35` remains hardcoded `"2400"`).
3. **X870E Granite Ridge PM Verdict:**
   - `GLOBAL_IS_GRANITE` (`0x1ca3504`) has **63 xrefs** in both Old and New ELFs (zero new Granite branches).
   - Growth in `AMD_PM_LOG::AMD_PM_LOG()` (`+5,493 B`), `get_pm_patch` (`+1,195 B`), and `amd_am3` (`+1,980 B`) belongs **100% to Strix Halo (`GLOBAL_IS_STRIX_HALO` `0x1ca3501`, `0x64xxxx`)**.
   - `AMD_PM_LOG::get_percore_power_offset()` (`MP1_C2PMSG 0xa8`) was removed.
   - `0x00620105` and `0x00620205` appear **0 times** in `.text`/`.rodata` of either ELF (the sole `0x62xxxx` literal is unchanged `0x00620204` at `0x2d5d44`). Consequently, zero new semantic labels, formulas, or physical units were added for Granite Ridge.

---

## 2. Dual-Mode Execution Contract (`SafeHardwareWrite` vs `FaithfulElfReplay`)

Every WRX90E and TRX50 controller in `gui/core/r8_amd_gaps.h` accepts `R8AmdExecMode`:

| Surface / Quirk | `R8AmdExecMode::FaithfulElfReplay` (Offline Audit) | `R8AmdExecMode::SafeHardwareWrite` (Default Live) |
|---|---|---|
| Direct-port EC `wait_free` / `wait_obf` / `Rd_ECRAM` | Exact port `0x66`/`0x62` sequence + `30 us` OBF delay, bounded by `R8EcLimits` so tests never hang. | Strictly bounded by `R8EcLimits`; returns `-ETIMEDOUT` on expiry and aborts remaining writes. |
| EC-SMBus bank 0 poll loop (`0x06..0x0b`, `0x30/0x31`) | Reproduces `ecsmb_poll_50_restarts_transaction` (`ebx == 0x32` restarts command, bounded by `maxLegacyRestarts`) and silent timeout fallthrough. | Clean completion on `bit 7 == 1` (even at poll 50, zero restarts), returns `-EIO` on `(st & 0x1f) != 0` and `-ETIMEDOUT` on expiry. |
| `tr5_mb2` & `tr5_mb` `lineEdit_22`/`lineEdit_23` blocker | Reproduces ELF quirk checking `lineEdit_2` (VSOC) for both Misc Offset and Core1 Offset. | Checks matching voltage rail (`lineEdit_3` VDDIO for Misc Offset; `lineEdit_5` Vcore1 for Core1 Offset). |
| `tr5_mb2` & `tr5_mb` invalid inputs / bus failures | Uses Qt `ok = nullptr` decimal parse (`""` skipped, bad text -> `0`), unconditional `"Applied!"` modal + `refresh()`. | Two-pass strict validation rejects bad/out-of-range text with `-EINVAL` and **0 bus writes**; propagates EC/SMBus/arbitration errors and suppresses `"Applied!"`. |
| `rw_ecram` write UI (`lineEdit`, `lineEdit_2`, `pushButton_2`) | Short-circuit empty check (`lineEdit` -> `lineEdit_2` -> `lineEdit_3` -> `"Nothing to Write!"`), unchecked `toUInt(&ok, 16)`, silent `uint8_t` truncation, `cached_bank` untouched, re-arms `first_value_armed = true` (next 2000 ms tick clobbers `lineEdit_2`), unconditional `"Applied!"`. | Requires `explicitWriteAuthorized == true` (`-EACCES` otherwise), strict hex byte validation `0x00..0xFF` & `bank <= maxBank` (`-EINVAL`, 0 writes), updates `cached_bank` on success only, keeps `first_value_armed = false`, reconnects timer cleanly and shows error modal on `-ETIMEDOUT`/`-EIO`. |
| `tr5_mb` `probe_6c==0` `lineEdit_15` (VDDIO LL, `0x9e9bf2`) | Reproduces verified ELF bug: gates on `lineEdit_15`, parses `lineEdit_13` (VCore1 LL) instead! Uses fixed `0x88`/`0xa0`. | Parses `lineEdit_15` properly and routes to probed `primaryAddress()` (`0x88`/`0x84`) & `secondaryAddress()` (`0xa0`/`0x90`). |
| `tr5_mb` `probe_6c==1` `vrm1928` / `vrm1929` offsets | Reproduces page mismatch (`vrm1928` page 1, `vrm1929` page 0) and `log2` XOR+1 negative double-negation quirk (`-39.0625 mV -> 0x000a`). | Aligns pages with `refresh()` (`vrm1928` page 0, `vrm1929` page 1) and encodes proper signed 16-bit 2's complement (`-39.0625 mV -> 0xfff6`). |
| `tr5_mb` `pushButton_7` BCLK (`d1_5`, `d1_6`) | Parses `d1_5` unconditionally even when empty (`"" -> 0.0`, safely guarded against C++ UB), 0 modals, 0 refresh. | Rejects empty / non-finite / `<= 0` / `> 1000` MHz inputs with `-EINVAL` and **0 bus writes**; masks SMN Scratch0/1 payloads to 16 bits (`0x4d43xxxx`/`0x4243xxxx`); 0 modals, 0 refresh. |
| VRM `stopec`/`startec` envelope | `EC[4, 0] = 0x00` / `0x02`. | RAII `R8EcArbitrationGuard` guarantees `startEc()` runs on every exit path and surfaces `resumeError` without masking. |

---

## 3. WRX90E `mbec-1405/*` Firmware-Open Boundaries (4 Items)

`r8Wrx90Mbec1405Boundaries()` exposes structured read-only diagnostic records for all 4 items, preserving verified R4–R7 static evidence without fabricating schematic, oscillator, or call-graph facts:

| Gap ID | Verified Static Evidence (R4–R7) | Unresolved External Boundary |
|---|---|---|
| `mbec-1405/callers` | Bank-3 handler -> `0xA722` -> `0x2033` (<=8 counts/step `0xFDED` -> `0x1052`, bounded by `0xF7AE`/`0xF78E`); `0xB3FE`/`0xB7A0`/`0xD01D` are callable routines. | No normal runtime caller proven for `0xB3FE`/`0xB7A0`/`0xD01D`; external ASUS 1405 capsule absent. |
| `mbec-1405/pin` | Fallback GPIO table (`0xE16B`) resolves selector `0x25` to bit 5 of byte 4 (XDATA `*04`). | MCU package pin, PCB net, and electrical conversion (PWM/DAC, V/mV/deg C) require schematic/hardware probing. |
| `mbec-1405/selector` | Bank 7 `0x5C20` / `0x84BE` / `0x8603` feed slot-5 setter via index `0x24`; second-page selector `0x9D79` exists in CODE. | Normal slot-5 caller reaching `0x9D79` remains unproven; external 1405 capsule absent. |
| `mbec-1405/timer` | Startup (`0xD154`, `0xE034`) loads Timer0 reload `0xF63B` (`2501` ticks to overflow), `TMOD=0x01`, `TCON=0x10`, `IE=0x82`. | Input oscillator frequency (Hz), divider, and wall-clock period (ms/us) require MCU datasheet or hardware measurement. |

---

## 4. X870E Granite Ridge PM Raw Audit & Integrity Guardrails

`classifyGranitePmRawAudit()` and `granitePmRawAuditJson()` enforce exact layout validation (`0x620105` = 1,828 B / 457 words; `0x620205` = 2,452 B / 613 words; rejects `options.hasBclk == true` and all non-Granite versions) and partition every storage position deterministically:

- **301 common words (`0..300`, `0x000..0x4b0`):**
  - **41** `calibrated_firmware_unit` (static SMU 98.84.0 reference units/counts/ASCII: word `19`, SVI `48..62`, max `64`, DPM `67..86`, max `271`, u32 counters `288..289`, ASCII tag `295`).
  - **19** `traced_uncalibrated_raw` = **13** `granite-common-r7-raw` (`2..11, 63, 270, 272`) + **6** `granite-common-known-raw` (`259..262, 269, 294`).
  - **241** `unlabelled_raw_word` (`0..1`, `12..18`, `20..47`, `65..66`, `87..258`, `263..268`, `273..287`, `290..293`, `296..300`).
- **30 array rows (18 core + 12 target/CCD):**
  - **22** `calibrated_firmware_unit` (15 core rows + 7 target rows with static MP5 98.84.0 units/codes/ratios).
  - **8** `traced_uncalibrated_raw` (`core/{0,4,12}`, `target/{0,1,2,6,8}`).
- **Non-finite preservation:** Any binary32 word with `(raw & 0x7f800000u) == 0x7f800000u` (qNaN, sNaN, `+Inf`, `-Inf`) sets `error = -EDOM`, preserves exact `raw` / `rawHex`, and emits `"stored_value":null` without aborting finite sibling words. Non-float common words (`288`/`289` unsigned 32-bit counters and `295` 4-byte raw ASCII tag, serialized with `"stored_value":null` and `"ascii_tag"`) never pass through `decodeBinary32` or trigger `-EDOM`.
- **Non-negotiable integrity flags (always `false`; offline capture decoders reject any `true` claim):**
  - `same_boot_verified = false`
  - `mp5_commit_verified = false`
  - `physical_core_binding_verified = false`
  - `physical_unit_verified = false`
  - `runtime_write_enabled = false`
  - `calibrated = false` and `unit = "unverified"` on all traced-uncalibrated and unlabelled raw entries.
- **4 `x-unknown` open boundaries (`r8GraniteXUnknownBoundaries()`):** `granite/mp5-commit`, `granite/physical-core`, `granite/runtime-calibration`, `granite/upstream-reply`.

---

## 5. Modular Registry Actions (`r8AmdGapsActions()`)

Signature exposed in [`gui/core/r8_amd_gaps.h`](../gui/core/r8_amd_gaps.h):

```cpp
octool::core::PanelActionTable r8AmdGapsActions();
```

Registered actions (14 entries):

| Board | Action | Editable | Description |
|---|---|---:|---|
| `wrx90e`, `trx50` | `r8-tr5-mb2-first-apply` | `true` | `tr5_mb2::on_pushButton_clicked` (Safe/Replay) |
| `wrx90e`, `trx50` | `r8-tr5-mb2-second-apply` | `true` | `tr5_mb2::on_pushButton_2_clicked` (Safe/Replay) |
| `wrx90e` | `r8-rw-ecram-write` | `true` | `rw_ecram::on_pushButton_2_clicked` (Safe/Replay) |
| `wrx90e` | `r8-mbec-1405-boundary` | `false` | Read-only 4-item `mbec-1405/*` boundary diagnostic |
| `tr5`, `trx50` | `r8-tr5-mb-first-apply` | `true` | `tr5_mb::on_pushButton_clicked` (Safe/Replay) |
| `tr5`, `trx50` | `r8-tr5-mb-second-apply` | `true` | `tr5_mb::on_pushButton_2_clicked` (Safe/Replay) |
| `tr5`, `trx50` | `r8-tr5-mb-bclk-apply` | `true` | `tr5_mb::on_pushButton_7_clicked` (Safe/Replay) |
| `x870e` | `r8-granite-pm-raw-audit` | `false` | Complete 301-common + 30-row Granite PM raw audit |
| `x870e` | `r8-granite-x-unknown-boundary` | `false` | Read-only 4-item `x-unknown` boundary diagnostic |

---

## 6. Verification & Scope Separation

- **Verified offline (no `.ko` loaded, no host hardware accessed):**
  - `gui/tests/r8_amd_gaps_core_test.cpp` compiled and executed with zero warnings/errors under both **MSVC 19.44** (`/W4 /WX`, `/FIgui\tests\test_assertions.h`) and **Clang 23.1.7** (`-std=c++11 -Wall -Wextra -Werror -UNDEBUG -static`), passing all 7 scenario groups covering direct-port EC bounds, EC-SMBus poll-50 parity/fix, WRX90E `tr5_mb2` + `rw_ecram` + `mbec-1405/*`, TRX50 `tr5_mb` all 3 click paths (including `lineEdit_15 -> lineEdit_13` replay vs fix), X870E `0x620105`/`0x620205` exact `41+19+241=301` & `22+8=30` partition, NaN/Inf `-EDOM` preservation, mandatory `false` provenance invariants, and all 14 registry decoders.
- **Deferred to Linux CI / Physical Hardware:**
  - Linux GCC/ASan/UBSan builds and Wave Integrator CMake/qmake/`board_panel.cpp` hookup.
  - Physical WRX90E / TRX50 / X870E hardware validation and any external BIOS 1405 / 2503 firmware measurements.

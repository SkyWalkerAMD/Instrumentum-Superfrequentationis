# R8.4-S02b — Hidden Board Engineering Tools & Inline `Get_AC_LL` Core Implementation

## 1. Overview & Scope

`R8.4-S02b` implements the strict C++11, Qt-free, mockable core logic and offline capture decoders for **all 19 always-hidden Qt engineering tool classes** plus the **inline `MainWindow::on_actionGet_AC_LL_triggered`** measurement engine (20 total registered actions exported by value via `octool::core::r84S02bActions()`).

- **Implementation files (disjoint ownership):**
  - [r84_s02b_board_eng.h](../gui/core/r84_s02b_board_eng.h) — transport seams composing `gui/core/r8_hw_transport.h`, all 20 S02b engines, compile-time `OCTOOL_ALLOW_LIVE_EC_FLASH` hard-block, and `PanelActionTable r84S02bActions()`.
  - [r84_s02b_board_eng.cpp](../gui/core/r84_s02b_board_eng.cpp) — pure C++11 implementation of all 19 classes, inline `Get_AC_LL`, FIPS 180-4 SHA-256 ROM verifier, and all 20 `PanelAction` capture decode callbacks.
  - [r84_s02b_core_test.cpp](../gui/tests/r84_s02b_core_test.cpp) — deterministic zero-sleep unit, negative, fault-injection, and hazard-regression suite verified under both MSVC 19.44 (`/W4 /WX`) and Clang 23.1.7 (`-std=c++11 -Wall -Wextra -Werror -static`).

## 2. Dual Execution Mode Policy (`R84S02bMode`)

| Mode | Purpose | Guarantees |
|---|---|---|
| `R84S02bMode::SafeHardwareWrite` *(default)* | Production / safe hardware operation | Fixes every cataloged hazard H01–H15 (no `exit(0)`, no UAF, single-shot PECI writes, fixed PCH switch, full 16-bit `SIO_SMB` word write, fixed SB-RMI status check, bounded polls, div-by-zero guard, live EC flash `-EPERM`). |
| `R84S02bMode::FaithfulElfReplay` | Differential audit / capture replay | Models read-side original ELF quirks (PCH `Quick`/`Send-Rec` switch fallthrough, `SIO_SMB` missing high byte, SB-RMI inverted `al` check, double-shot PECI reads) strictly against mock/capture doubles. **Never** re-enables `exit(0)`, heap UAF, infinite spins, double-shot PECI writes, or live `flashec` SPI erase/program. |

## 3. Complete 20-Action Registry & Class Matrix

Exported by value via `octool::core::PanelActionTable octool::core::r84S02bActions()` (matching `board_panel.cpp::findR8PanelAction`'s `PanelActionTable (*)()` contract):

| # | `board` | `name` | `editable` | Original Class / Action | Core C++11 Engine | Group |
|---:|---|---|---:|---|---|---|
| 1 | `global` | `s02b-bios-cap` | `true` | `bios` (`actionBIOS`) | `R84BiosCapBuilder` | B |
| 2 | `global` | `s02b-clkgen` | `true` | `clkgen` (`actionASUS_ClockGen`) | `R84ClkGenController` | B |
| 3 | `global` | `s02b-ecsmbus` | `true` | `ecsmb_window` (`actionECSMBUS`) | `R84EcSmbusController` | A |
| 4 | `global` | `s02b-ezvalues` | `false` | `ezvalues` (`actionEZValues`) | `R84EzValues` | B |
| 5 | `global` | `s02b-filter-stub` | `false` | `filter` (`mainwindow4::filter_but_changed`) | `R84OscFilterStub` | D |
| 6 | `global` | `s02b-fivr-vtargets` | `true` | `fivr_vtargets` (`actionFIVR_VTargets`) | `R84FivrVTargetsController` | B |
| 7 | `global` | `s02b-flashec-mock` | **`false`** | `flashec` (`actionFlash_EC`) | `R84FlashEcEngine` | E |
| 8 | `global` | `s02b-get-ac-ll` | `false` | `MainWindow::on_actionGet_AC_LL_triggered` | `R84GetAcLlEngine` | Inline |
| 9 | `global` | `s02b-usb-osc` | `false` | `mainwindow4` (`actionUSB_OSC2`) | `R84UsbOscController` | D |
| 10 | `global` | `s02b-mps2971` | `true` | `mps2971` (`actionMPS_on_ECSMB`) | `R84Mps2971Controller` | C |
| 11 | `global` | `s02b-nct-sio` | `true` | `nct_sio` (`actionNCT_SIO`) | `R84NctSioController` | A |
| 12 | `global` | `s02b-osc-clamp` | `true` | `osc_clamp2` (`actionOSC_Clamp`) | `R84OscClampController` | D |
| 13 | `global` | `s02b-pch-smbus` | `true` | `pchsmbus` (`actionPCH_SMBUS`) | `R84PchSmbusController` | A |
| 14 | `global` | `s02b-peci` | `true` | `peci` (`actionPECI`) | `R84PeciController` | A |
| 15 | `global` | `s02b-rawvrm-sa` | `true` | `rawvrm_window3` (`actionRaw_SA_VRM`) | `R84RawVrmSaController` | C |
| 16 | `global` | `s02b-ir3520-pch` | **`false`** | `rawvrm_window4` (`actionIR3520_on_PCH`) | `R84Ir3520PchController` | C |
| 17 | `global` | `s02b-sbrmi` | `true` | `sbrmi2` (`actionSB_RMI`) | `R84SbRmiController` | A |
| 18 | `global` | `s02b-slipstream-ec` | **`false`** | `slipstream_ec` (`actionSlip_Stream_EC`) | `R84SlipstreamEcEngine` | E |
| 19 | `global` | `s02b-vrmread-sa` | `false` | `vrmread_sa` (`rawvrm_window3::pushButton`) | `R84VrmReadSaController` | C |
| 20 | `global` | `s02b-zenith-soc-vrm` | `true` | `zenithsoc` (`actionZenith_SOC_VRM`) | `R84ZenithSocVrmController` | C |

## 4. Safety, Security & Hazard Disposition Matrix (H01–H15)

| ID | Hazard in Original Linux ELF | C++11 Core Guard / Fix |
|---|---|---|
| **H01** | `flashec` raw ITE SPI `CHIP ERASE (0xC7)` + 512× `PAGE PROGRAM (0x02)` over ports `0xAA1..0xAA3` (motherboard brick risk) | **Compile-time** `#ifdef OCTOOL_ALLOW_LIVE_EC_FLASH #error` + **runtime** `isLiveHardwareFlashAllowed() == false` + `IR84VirtualFlashDevice::isOfflineMockDevice()` gate returning `-EPERM` with 0 SPI writes on any live backend; `PanelAction::editable == false`. Offline mock path supports `"MBEC-"` at `0xE587`/`0xF436`/scan + patching `0x200f`/`0xec02` + `0xec1f = 0x4d` + readback verify. |
| **H02** | `slipstream_ec` zero bounds checks & unbounded `strlen()` scanning `"MB"` in 16–32 MB BIOS ROMs | Strictly offline immutable-input buffer copy (`PanelAction::editable == false`), `0x800`-stride Cortex-M Sig A/B scan + bounded fallback (`0x1060000`/`0x1800000`), bounded metadata scan safe on non-NUL-terminated ROMs, and FIPS 180-4 SHA-256 digest of output copy. |
| **H03** | `actionUSB_OSC2` & `actionGet_AC_LL` call `exit(0)` on Linux when `GetComPort()` returns `0xff` | Replaced with structured `-ENODEV` (`"Device not found!"`); `exit()` is never called. |
| **H04** | `bios::on_cap_clicked` heap UAF on temporary `std::string::c_str()` (>15 chars) | `R84BiosCapBuilder` retains owned `std::string` paths alive for the entire stream lifecycle plus pure buffer `buildCapBuffer()`. |
| **H05** | `peci` double-shot `Custom_Write` writes to the CPU twice back-to-back | `R84PeciController::customWrite` is strictly single-shot in all modes; read ops are single-shot in `SafeHardwareWrite` and 2× only in `FaithfulElfReplay`. |
| **H06** | `pchsmbus` missing switch `break`s (`Quick` → `Receive_Byte` → `I2C_READ`), uninitialized stack word in `Process Call`, read fail typo | `SafeHardwareWrite` executes exact single protocol, honors `1..32` byte count, passes initialized `uint16_t` to `Process Call`, rejects Write `I2cRead` with `-EINVAL` (`"Choose Read!"`), and returns `"SMBUS Read Failed!"`. |
| **H07** | `SIO_SMB::Wr_Smb_Word` omits high byte (`base+0x01`); `nct_sio` routes `BLOCK` write to `Wr_Smb_Word` | `R84SioLowLevelTransport::writeSioSmbWord` writes both `base+0x00` (lo) and `base+0x01` (hi) in `SafeHardwareWrite`; `R84NctSioController::writeSmb(Block)` returns `-ENOTSUP` and reports `"SMBus Write Failed!"`. |
| **H08** | `SIO_SB_RMI::Wr_sb_rmi_reg` tests `bool` return `al` instead of reg `0x37` status byte | `R84SioSbRmiTransport::mailboxCmd` inspects `statusByte` (`0x00` = success, non-zero mapped via `decodeStatusCode`) in `SafeHardwareWrite`; `FaithfulElfReplay` reproduces the legacy `"CMD Aborted"` bug for audit comparison. |
| **H09** | `actionGet_AC_LL` divides by `(int)max_i` with no zero guard (`SIGFPE`/UB) | Guards `!std::isfinite(max_i) || static_cast<int>(max_i) <= 0` → returns `-EDOM` and still executes RAII restore of `MSR 0x1AD` and VRM offset mode. |
| **H10** | Unbounded status polls in `SIO_SMB`, `SIO_SB_RMI`, and `MB_SMB::SMB_RD_I2C_READ` | Every poll loop enforces finite `R84S02bPollLimits` + `R8Clock` delays and `checkpoint()`, returning `-ETIMEDOUT` or `-ECANCELED`. `R84SioSbRmiTransport::processCall` caps retries at 10. |
| **H11** | `ezvalues` shifts 32-bit `1u << 32` (UB when `width == 32`) | Uses `uint64_t` / explicit `width == 32 ? 0xFFFFFFFFu : ((1ULL << width) - 1)` and rejects invalid bit ranges with `-EINVAL`. |
| **H12** | `flashec` 512 KB `malloc` leak; `ecsmb_window` negative row throw, unclamped Read block count, append-without-clear address list | Zero raw `malloc` (RAII `std::vector<uint8_t>`); bounds-checked row `[0, 31]`; clamped block count `[1, 32]` (default `8`); `populateValidAddresses` clears prior results before scanning. |
| **H13** | `rawvrm_window4` unwired buttons / read-only `vrm1405b`; `filter` uninitialized stub | `R84Ir3520PchController::attemptWrite` returns `-EPERM` and `editable == false`; `R84OscFilterStub` models `setupUiCalled() == false` and orphaned `"Applied!"` notice. |
| **H14** | Double-call toggle-clear refresh quirk in `ecsmb_window`, `pchsmbus`, `rawvrm_window3`, `zenithsoc` | All controllers clear and populate deterministically in a single pass. |
| **H15** | `nct_sio`, `peci`, `vrmread_sa` timer leak on close | Explicit `startPolling()` / `closeAndStopPolling()` lifecycle state on all three controllers. |

## 5. Key Verified Hardware Protocols & Tables

- **`nct_sio` Bank 4 Telemetry:** 17 standard voltages (`8 mV/LSB` on `VCORE/VIN0..4/7..9`; `16 mV/LSB` on `AVSB/3VCC/3VSB/VBAT/VTT/VIN5/VIN6/VHIF`) + 5 NVL-only channels (`VIN10..14` @ `0x71..0x75`, `8 mV/LSB`) + 6 signed temperatures (`TSI0/1` with fraction byte discard, `agent0/1_cal_temp`, `ByteTemp0/1`) + optional `EC[0, 0x3b]`.
- **`clkgen`:** Mode 0 EC Bank 2 (`0xc3/0xc4`, commit `0xc0 = 1/2`) with exact 16-entry `div_cal` & 18-entry `div_cal_back`; Mode 1 ADL+ EC-I2C `0xd2` (`(EC[0,1]&0x1f)==0` gate, Page 1 `0xfd=1`, 8-byte fractional nibble `wr_cg_div_fd0` at `0xe0`).
- **`fivr_vtargets`:** 5 Bank-1 domains (`SA1n2`, `VCCU1n2`, `HT31`, `Ring`, `Core` selected via `EC[1, 0x37]`, Normal `0x28/29`, Reset `0x2c/2d`, 10-bit left-justified `3.125 mV/LSB`) + 13 Bank-3 ADC pairs (`SA1..Core3`).
- **`mps2971` (`vrm2971` @ `0x40`, `checkvrm()==4`):** Verified Loadline LUT `{0x47, 0x3c, 0x35, 0x2b, 0x20, 0x15, 0x0b, 0x00}` (Page 2 `0x09`/`0x06`), VCore `5 mV/LSB` (Page 0 `0x21`/`0x6b` + Page 2 `0x03`), `dis_ocp1` & `dis_otp` with `stopec()` (`EC[0, 0x40] &= 0xbf`).
- **`USBOSC2` (`2E3C:5740`) & `osc_clamp2`:** `0.8058608 mV/LSB` (12-bit 3.3 V ADC), exact 15-band `"bps"+u32_le` prescaler table (`1,500,000` down to `1,020`), top/bottom-3% VT clamp curve (`>1000 mV` filter, Intel ADC `*1.11`), and 14 EC Bank-1 BE16 (`6.25 mV/LSB`) writes at `0x80..0x86` (Intel) or `0x92..0x98` (AMD).
- **`Get_AC_LL` (`rd_ec_ll_cometi`):** All 9 cases (`0..8`) including exact `EC[0, 0xf1]` thresholds (cases 2–4) and `CSWTCH.1093..1096` tables (cases 5–8), 50-sample idle baseline (`1000 us` spacing), `MSR 0x1AD` lock/restore, `max(1, cpus - 4)` workers, and guarded `DC_LL`/`AC_LL` division.

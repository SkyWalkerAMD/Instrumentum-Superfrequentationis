# R8.2b Hardware Transport, EC, SMBus/I2C, VRM & Dynamic-Freq Specification

## Overview

This document records the clean-room C++11 implementation of the R8.2b hardware transport, EC mailbox/arbitration, Synopsys `DW_apb_i2c` (`NVL_I2C_MASTER`), Intel PCH SMBus (`MB_SMB`), VRM controller family (`vrm2308`, `vrm3701`, `vrm2825`, `vrm2901`, `vrm1356`, `checkvrm` / `VRM_PARENT`), and Nova Lake dynamic-frequency / SA PLL subsystems in `gui/core/r8_bus_vrm.h` and `gui/core/r8_bus_vrm.cpp`.

All code compiles cleanly under strict C++11 (`-std=c++11`, `CMAKE_CXX_EXTENSIONS OFF`) with zero Qt headers, zero OS headers, and zero warnings under both MSVC `/W4 /WX` and Clang `-Wall -Wextra -Werror`.

### Source & Test Files

- Public header: `gui/core/r8_bus_vrm.h`
- Implementation: `gui/core/r8_bus_vrm.cpp`
- Unit & mutation tests: `gui/tests/r8_bus_vrm_core_test.cpp`
- Transport interfaces: `gui/core/r8_hw_transport.h`
- Offline capture hook: `gui/core/board_panel_registry.h` (`const octool::core::PanelActionTable &r8BusVrmActions()`)

---

## Dual Execution Modes (`R8ExecutionMode`)

| Mode | Purpose | Guarantees |
|---|---|---|
| `R8ExecutionMode::SafeHardwareWrite` *(default)* | Production / live hardware path | Fixes all original `write_hazard` and `legacy_quirk` defects, enforces finite poll bounds (`-ETIMEDOUT`/`-EBUSY`), reference-counted EC arbitration, buffer bounds checks, and full 64-bit `base + offset` MMIO writes. |
| `R8ExecutionMode::FaithfulElfReplay` | Offline parity / quirk witness testing | Reproduces documented original Linux ELF calculation/dispatch quirks (e.g., `vrm3701::wr_vcore2` loop-0 alias, LINEAR11 `-u` exponent bug, `vrm2825` rail-2 LL/scale bugs, `vrm2901` `startec` leak, flat unnested EC arbitration, poll-51 reissue) while keeping loops bounded and trapping OOB hazards with `-ERANGE` (zero C++ UB or infinite hangs). |

---

## 1. Safe Base+Offset MMIO (`R8SafeMmioWindow`)

### Original Binary Defects Resolved
- **`RW_MMIO::Wr_MMIO` (`0x238820`), `Wr_MMIO8` (`0x238ee0`), `Wr_MMIO64` (`0x238f00`)**: omitted adding `this->base_addr`, writing to physical `0x0 + offset` instead of `base_addr + offset`.
- **`Write_MMIO64` (`0x37a3f9`)**: `/dev/mem` fallback zero-extended 32-bit `ebp`, destroying bits `[63:32]` of 64-bit MMIO writes.

### Clean-Room Design
- `R8SafeMmioWindow` delegates every 1/2/4/8-byte read and write through `r8MmioRead` / `r8MmioWrite` (`gui/core/r8_hw_transport.h`), strictly validating `baseAddress + offset` integer overflow, optional `windowSize` bounds, width validity (`{1, 2, 4, 8}`), and `R8LowLevelBus::checkpoint()` before issuing bus operations.
- `R8SafeMmioWindow::resolveMchbar(bus, isNvl, outBase)` reads PCI `0:0.0` `0x48` (clearing enable bit 0) and ORs `(pci[0x4c] << 32)` when `isNvl` is true, rejecting `0` or `0xffffffff` with `-ENODEV`.

---

## 2. EC Banked Transport, Arbitration & EC-SMBus (`R8EcPortTransport`, `R8EcSmbusTransport`)

### Original Binary References & Fixes
- **`EC::wait_free` (`0x4c1680`, old `0x4b1600`) & `EC::Rd_ECRAM` (`0x4c2a60`, retry loop `0x4c2ae8..0x4c2b31`)**: direct port `0x66`/`0x62` polling had infinite IBF spin-waits and an infinite OBF retry loop (plus 1-byte heap allocation per read). `EC::wait_obf` (`0x4c29a0`, 5 reads / 4×30 µs sleeps) and `EC::wait_obf_long` (`0x4c1770`, old `0x4b16f0`, 302 reads / 301×30 µs sleeps) are replaced by finite `R8EcLimits` bounds (`maxStatusPolls`, `pollDelayUs`, `maxObfRetries`, `maxReadReissues`), returning `-ETIMEDOUT` or `-ECANCELED` with zero heap allocation.
- **`Rd_EC_I2C_Cmd` (`0x3b0550`, opcode `0x31`) & `Wr_EC_I2C_Cmd` (`0x3aebf0`, opcode `0x30`) + SMBus `0x06..0x0b`**:
  - Bank-0 mailbox layout: `[0x00]` opcode, `[0x01]` status (`0x80` done, `0x1f` error bits), `[0x02]` 8-bit addr, `[0x03]` reg, `[0x04..0x23]` 32-byte payload, `[0x24]` block length (cleared to `0` on exit by `0x30`/`0x31`), `[0x28]` bus select.
  - `SafeHardwareWrite` eliminates the poll-#51 (`ebx == 0x32`) command reissue loop and poll-#52 (`ebx == 0x33`) timeout fall-through, returning `-ETIMEDOUT` (zeroing output buffers) on timeout and `-EIO` on non-zero `[0x01] & 0x1f`. Payload lengths outside `[1, 32]` return `-EINVAL`.
- **Reference-Counted EC Arbitration (`R8EcArbitrationGuard`)**:
  - Original flat `stopec()`/`startec()` (`0x446bf0`/`0x446c40`, `EC[4,0] = 0 / 2`) broke atomicity whenever `vrm2308::set_loop()` called `switch_page_prologue()` inside a `vrm3701` method, prematurely writing `EC[4,0] = 2` before page selection and register access.
  - In `SafeHardwareWrite`, `R8EcPortTransport` reference-counts `stopDepth_`: `EC[4,0] = 0` is written only on `0 -> 1` and `EC[4,0] = 2` only on `1 -> 0`. Unbalanced `startEc()` returns `-EPROTO`, and `startEc()` failures surface through `R8EcArbitrationGuard`'s `resumeErrorOut`.
  - `clearEcVrmFlag()` implements `VRM_PARENT::stopec()` (`0x3c5060`) clearing bit 6 of `EC[0, 0x40]`.

---

## 3. Synopsys `DW_apb_i2c` Master (`R8NvlI2cMaster`)

- **Device & Base:** PCI `80:15.2` (packed `0x80aa`), default BAR0 `0x000002000029b000ULL`, accessed exclusively via `R8SafeMmioWindow` (`base + offset`).
- **Fixes Applied in `SafeHardwareWrite`:**
  1. **PCI Command (`0x04`) RMW:** `programPciDevice()` (opt-in via `programPciBar0`) preserves PCI Command `[15:0]` and sets bit 1 (`Memory Space Enable`), instead of writing `orig_bar0` into PCI `0x04`.
  2. **`configI2c()`:** Disables `IC_ENABLE (0x6c)` and waits (bounded) on `IC_ENABLE_STATUS (0x9c).bit0 == 0` before updating `IC_CON (0x00)` (Fast 400 kHz / Master / Restart `0x25`) and `IC_TAR (0x04)` (7-bit addressing).
  3. **`isBusy()`:** Checks `(IC_STATUS & 0x21) != 0` (`ACTIVITY | MST_ACTIVITY`), fixing original `(status & 0x21) == 1` which returned `false` while `MST_ACTIVITY` was asserted.
  4. **Bounded `txRx()`:** Triggers `resetController()` when `!TX_EMPTY`, reads all 11 clear-on-read registers `{0x40, 0x54, 0x44, 0x48, 0x4c, 0x50, 0x58, 0x5c, 0x60, 0x64, 0x68}`, returns `-EBUSY` if busy wait expires (never falling through), bounds RX FIFO drain / TX empty / RX RFNE waits (`-ETIMEDOUT`), enforces `rxLen <= 512` (eliminating `SMB_RD_I2C_READ`'s stack overflow), and zeroes caller buffers on every error.
  5. **3-State `probeAddress()`:** Classifies NACK abort (`IC_TX_ABRT_SOURCE & 0x07`) as `Miss`, clean read as `Hit`, and timeouts / busy / arbitration lost / MMIO errors as `BusError`.

---

## 4. Intel PCH SMBus Master (`R8MbSmbTransport`)

- **Discovery (`R8MbSmbTransport::discover`):** Selects MMIO BAR0 for `8086:6e23` (Nova Lake) or `8086:7f23` (Arrow Lake), rejecting unmapped `0` or `0xffffffff` BAR dwords with `-ENODEV`, and falling back to Port I/O `0xefa0`.
- **3-State `probeAddress()` (`MB_SMB::valid_address`):**
  - `Hit`: `HOST_BUSY == 0`, `(HST_STS & 0x1c) == 0`, `INTR (0x02)` set.
  - `Miss`: `HOST_BUSY == 0`, `DEV_ERR (0x04)` set (clean device NACK).
  - `BusError`: pre-wait busy (`-EBUSY`), post-wait timeout (`-ETIMEDOUT`), `BUS_ERR (0x08)` / `FAILED (0x10)` (`-EIO`), or underlying I/O / MMIO error. Never conflates timeout with `Hit`.
- **Block Transfer Fixes (`InternalI2CBlock` & `InternalI2CBlock2`):**
  - Validates `1 <= len <= 32` (`-EINVAL` otherwise).
  - Sets `AUXC (+0x0d) = 0x03` (`AAC | E32B`), fixing `InternalI2CBlock2`'s missing `AUXC = 0x03`.
  - Reads `HST_CNT (+0x02)` to reset FIFO pointer and sets `HST_D0 (+0x05) = len`, fixing `InternalI2CBlock` / `InternalI2CBlock2`'s missing length write.
  - Uses byte-wide `base + offset` MMIO writes (never 64-bit RMW clobbering `HST_STS`/`HST_CNT` and never writing to physical `0x0 + offset`).
  - Bounds `InternalSmBusStart2` completion polling (`-ETIMEDOUT`, eliminating the infinite spin loop).
  - Checks readback byte count against caller buffer length (`-EIO` on truncation, `-EMSGSIZE` on oversized reply, zeroing buffer on failure).

---

## 5. VRM Controllers & Factory

| Class / Function | Original Coordinates | SafeHardwareWrite Fixes | FaithfulElfReplay Witness |
|---|---|---|---|
| `checkVrm()` & `R8VrmFactory` | `0x44b9e0`, `0x3cc4b0`, `0x3ccec0` | Strix Halo `"Pro WS"` + `0x42` -> `0x18` (`0xb09` `vrm2825`); NVL `0x40[0x99]` in `{0x5254, 0x5452, 0x5202}` -> `0x17` (`0xe76` EC-SMB `vrm3701(0)` — disambiguated from `0xe75` NVL-I2C `vrm3701(3)` where original `VRM_PARENT` overloaded `0xe75`, so `createByTypeId(chk.typeId, deps)` matches `createByVrmCode(chk.vrmCode, deps)` on EC-only hosts), `0x2502` -> `0x16` (`0xb56`), else `0x15` (`0x54c` `vrm1356`); RAII `std::unique_ptr` fixes `VRM_PARENT` destructor leaks; `BusError` fails closed. | — |
| `R8Vrm2308` | `0x265e10`, `0x233330`, `0x233410`, `0x2337e0`, `0x236f88` | Bus modes `0..3` (`3` skips `0xef/0x24/0x64` init), 8-entry `i_scale1` table, LE `rd32`/`wr32`, `dis_ocp1/2`, `wr_vcore2(0)` page `4`, nested RAII EC guard. | Flat unnested `switch_page_prologue`/`set_loop` EC resume witness. |
| `R8Vrm3701` | `0x266120`, `0x232720`, `0x237130`, `0x2369d0`, `0x236630`, `0x264480` | (1) `writeVcore(2, mv)` writes **loop 1**; (2) `writeVcore(rail, 0)` clears `0xcf` bit 11 override; (3) `readOffset` sign-extends `int8_t` before `*5` and always releases `startEc`; (4) `getIout` uses standard signed 5-bit PMBus LINEAR11 exponent; (5) `writeLoadline` clamps `[1, 7]`; (6) `disableOcp` rejects wrong-class `vrm2308::dis_ocp1` (`-ENOTSUP`). | Reproduces all 6 original bugs (trapping `level <= 0` with `-ERANGE` to avoid UB). |
| `R8Vrm2825` | `0x3cb460`..`0x3ce904` | (1) `getIout(2)` uses rail-2 scale `[+0x690]` (`0x78[7:5]`); (2) `writeLoadline(2, level)` uses rail-2 table `{0x4f, 0x43, 0x3c, 0x30, 0x24, 0x18, 0x0c, 0x00}` matching `rd_ll2`; (3) `readOffset` uses full 10-bit two's-complement sign extension; (4) `writeOcp`/`writeVmin`/`writeVmax` clamp safely; `disableOcp(0)` -> `wr_ocp1(512.0)`. | Reproduces rail-1 `iScale1` reuse, `CSWTCH.1043` rail-2 mismatch, and `(w & 0x300) == 0x300` offset quirk. |
| `R8Vrm2901` | `0x3c6d00`..`0x3c80e0` | Strix Halo `245 + 5*w21` + `0x62` gate (`0x5007`) vs non-SH `490 + 10*raw8`; `readVcore(1/2)` releases `startEc` even when `(0x62 & 0x1f) != 7`; `writeVcore` validates `mv >= base`. | Reproduces early return skipping `startEc` on `(0x62 & 0x1f) != 7`. |
| `R8Vrm1356Svid` | `0x3d0fe0` | `writeSvidCmd(page, cmd, data)` executes exact sequence under `R8EcArbitrationGuard`: `[0x00]=page`, 4B SMBus block (`0x0a`) `[0xfd]={data&0xff, cmd, page, 0}`, `[0xfe]=0x20`, `[0xfe]=0x1d`. | — |

---

## 6. Dynamic-Freq, SAGV Timing Guard & SA PLL Status (`R8DynamicFreqController`)

- **`getDynamicFreq` (`0x241f00`):** Writes `0x80000022` to `MCHBAR + 0x5da4`, polls bit 31 with finite bound (200×1 µs, returning `-ETIMEDOUT` in Safe mode), reads `MCHBAR + 0x5da0 & 0xff`.
- **`setDynamicFreq` (`0x242000`):** Writes `point` to `MCHBAR + 0x5da0` and `0x80000122` to `MCHBAR + 0x5da4`, with bounded completion poll in Safe mode.
- **`readMemTimingWithSagvGuard` (`NVL_MEMTWEAKIT_Timings::getval_frommem2` `0x24e6a0`):**
  - When `(target >> 5) == cur`, switches SAGV to `alt = (cur == 3) ? 1 : (cur + 1)`.
  - Issues MSR `0x150` OC mailbox command `(0x8000001e | (reg << 8) | (target << 16)) << 32`, polls bit 63 (max 100 polls), performs the R8 post-poll `Rdmsr(0x150)` (`0x24e792`), and extracts `(eax & mask) >> shift`.
  - Guarantees SAGV restore (`setDynamicFreq(cur)`) on both success and MSR failure/timeout, surfacing `restoreError` if restore fails.
- **`getSaPllStatus` (`nova_lake_cpu::get_sa_pll_status` `0x24e860`):** Replaces removed `get_ngu_freq()` (`0x3846f0`) via 64-bit `MCHBAR + 0x5848` read, decoding `bits[63:56]` with zero-fallback `48` (`0x30`, replacing old `30` / `0x1e`) and `bits[31:24]` (`midField`).

---

## 7. Offline Capture Registry (`r8BusVrmActions()`)

Signature exposed in `gui/core/r8_bus_vrm.h`:

```cpp
const octool::core::PanelActionTable &r8BusVrmActions();
```

Registered read-only offline capture actions:
1. `("global", "r8-ec-i2c-transport")` — Banked EC RAM, nested `R8EcArbitrationGuard`, and `Rd_EC_I2C_Cmd` (`0x31`) replay.
2. `("nvl", "r8-nvl-i2c-master")` — Synopsys `DW_apb_i2c` (`NVL_I2C_MASTER`) status, `MST_ACTIVITY`, and read transfer replay.
3. `("global", "r8-mb-smb-probe")` — `MB_SMB` PCI discovery (`8086:6e23` / `8086:7f23` / `0xefa0`) and 3-state `probeAddress` replay.
4. `("global", "r8-vrm-controller")` — `checkVrm` and `vrm3701` PMBus LINEAR11 safe vs replay decode.
5. `("nvl", "r8-dynamic-freq")` — `GET_DYNAMIC_FREQ`, SAGV-guarded `getval_frommem2`, and `get_sa_pll_status` replay.

---

## 8. Verification Status

- **MSVC 19.44.35230 x64 (`/W4 /WX /MT /O2 /FI.../test_assertions.h`)**: 0 warnings, 0 errors; `r8_bus_vrm_core_test` **9/9 scenario groups passed**.
- **Clang 23.1.7 `llvm-mingw` (`-std=c++11 -O3 -Wall -Wextra -Werror -UNDEBUG -static`)**: 0 warnings, 0 errors; static PE import check verified zero `libunwind.dll`/`libc++.dll` dependencies; `r8_bus_vrm_core_test` **9/9 scenario groups passed**.
- **Mutation verification**: Confirmed that injecting original bugs (omitting `baseAddress_` in MMIO writes, aliasing `vrm3701::wr_vcore2` to loop 0, negating unsigned LINEAR11 exponent, or conflating PCH SMBus timeout with `Hit`) causes `r8_bus_vrm_core_test` assertions to fail deterministically, and the intact implementation passes cleanly.
- **Not run locally**: Linux GCC ASan+UBSan and live physical hardware validation (pending Wave Integrator / Linux VM / hardware acceptance).

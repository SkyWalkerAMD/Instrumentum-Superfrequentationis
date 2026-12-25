# R8.4-S01 Low-Level `RW_*` Debug Tools Core (`gui/core/r84_s01_rw_debug.{h,cpp}`)

## Overview

Slice `R8.4-S01` implements the zero-Qt, strict C++11 core controllers, preset tables, completion-code decoders, bounded hardware transports, and offline capture registry actions for all **8 low-level debug tool classes** recovered from `octool-linux/octool`:

| # | Original Class | `MainWindow` Action | Core Controller | Offline Registry Action (`board = "global"`) |
| :-: | :--- | :--- | :--- | :--- |
| 1 | `rw_msr` | `actionRW_MSR` (`0x9079a0`) | `R84RwMsrController` | `r84-s01-rw-msr` |
| 2 | `rw_ioport` | `actionRW_IOPort` (`0x907ea0`) | `R84RwIoPortController` | `r84-s01-rw-ioport` |
| 3 | `rw_pci` | `actionRW_PCI` (`0x907a80`) | `R84RwPciController` | `r84-s01-rw-pci` |
| 4 | `rw_memory` | `actionRW_Memory` (`0x907a10`) | `R84RwMemoryController` | `r84-s01-rw-memory` |
| 5 | `rw_ecram` | `actionRW_ECRAM` (`0x907af0`) | `R84RwEcRamController` + `R84BoundedEcPortAdapter` | `r84-s01-rw-ecram` |
| 6 | `rw_ocmb` | `actionRW_OCMB` (`0x907ca0`, `!GNR && !NVL`) | `R84RwOcmbController` (`Client` / `Spr`) | `r84-s01-rw-ocmb` |
| 7 | `rw_ocmb_gnr` | `actionRW_OCMB` (`0x907ca0`, `GNR \|\| NVL`) | `R84RwOcmbController` (`GnrSp` / `Nvl`) | `r84-s01-rw-ocmb-gnr` |
| 8 | `rw_biosmb` | `actionRW_PCODE_MB` (`0x907d50`) | `R84RwBiosMbController` (`GnrSpPunitPcie` / `Msr607_608`) | `r84-s01-rw-biosmb` |

All hardware I/O flows exclusively through the typed transport seams in [r8_hw_transport.h](../gui/core/r8_hw_transport.h) (`R8LowLevelBus`, `R8EcTransport`, `R8EcArbitrationGuard`, `R8Clock`, `r8MmioRead`, `r8MmioWrite`), with deterministic virtual-clock testing and zero OS/Qt/driver header dependencies.

---

## Execution Policy: `SafeHardwareWrite` (Default) vs `FaithfulElfReplay`

Every controller accepts `R84S01Mode`:

- **`R84S01Mode::SafeHardwareWrite` (Default):** Production mode for live hardware and GUI/CLI callers. Enforces strict hex validation (`r84ParseHexStrict`), alignment/range bounds, RAII EC arbitration, finite `RUN_BUSY` / EC poll timeouts (`-ETIMEDOUT`), and eliminates every verified `write_hazard`, crash, and inverted display bug.
- **`R84S01Mode::FaithfulElfReplay` (Quirk-Witness Mode):** Deterministic offline audit/differential test mode that models the original Linux ELF quirks and sets explicit witness flags without ever causing C++ UB, uncaught exceptions, or infinite loops.

---

## Remediated Safety & Correctness Hazards (All 8 Classes)

### 1. `rw_msr` (`R84RwMsrController`)
- **Off-by-+2 Core Auto-Fill Fix (`0x6beecc..0x6bf1f7`):** Original `refreshit()` checked `comboIndex == i - 1` instead of `comboIndex - 1 == i`, causing Core `k` (`k >= 1`) to auto-fill Core `k + 2`'s `EDX`/`EAX` and leaving `first_fill` stuck permanently for the last 2 cores. `SafeHardwareWrite` matches exact physical core `k` (`comboIndex - 1`) and clears `firstFill_` cleanly.
- **Duplicate `QTimer::timeout()` Connect Fix (`0x6be50c`):** Repeated `Read` clicks in the original ELF stacked duplicate `timeout() -> refreshit()` connections. `SafeHardwareWrite` maintains an invariant of at most 1 active timer connection (`activeTimerConnections() <= 1`) and tears it down explicitly on `close()`.
- **Per-Core Filtering & Kernel Error Propagation:** Selecting a single core reads **only** that core's logical CPU ID (`physicalCoreLogicalIds[k]`) instead of scanning every physical core; failed `msrRead` calls zero `eax`/`edx` (never leaking uninitialized stack bytes), suppress auto-fill from failed reads, and propagate `-EIO` / `-EACCES`.

### 2. `rw_ioport` (`R84RwIoPortController`)
- **Speculative 256-Port Scan Hazard:** Original `refreshit()` unconditionally scanned 256 consecutive I/O ports (`base + 0x00..0xFF`) every 2 s, risking side-effect reads on read-sensitive EC (`0x62`/`0x66`), Super I/O, SMBus, and ACPI PM registers. `SafeHardwareWrite` defaults to `allowRangeScan256 = false` (single-port read only).
- **16-Bit Wraparound Guard:** Opt-in 256-port range scan rejects `basePort > 0xFF00` with `-ERANGE` (zero bus reads), and 16-bit `Word` access rejects `0xFFFF` so reads/writes never wrap across `0x0000`.
- **Duplicate Connect & Width Bounds:** Maintains single-slot timer connection and strictly enforces Byte (`0x00..0xFF`) / Word (`0x0000..0xFFFF`) value ranges.

### 3. `rw_pci` (`R84RwPciController`)
- **Empty `pciList.at(-1)` Crash Fix (`0x9bb7c0` / `0x9ba520`):** Original `refreshit()` and `Write` indexed `pciList.at(comboBox->currentIndex())` unconditionally, throwing uncaught `std::out_of_range` when `GetPciDeviceList()` returned empty (`currentIndex() == -1`). `SafeHardwareWrite` returns `-ENODEV` cleanly (and `-EINVAL` for invalid indices) and disables polling.
- **Trailing `\n` Removal (`0x9bae5c`):** Removes the accidental trailing newline from `comboBox` labels (`Bus 0xBB,Dev 0xDD,func 0xF,VID 0xVVVV,DID 0xDDDD`).
- **Config Space Alignment & Extended 4 KB ECAM Bounds:** Enforces 4-byte DWORD alignment (`(offset & 3) == 0`) and strict bounds: legacy `0x00..0xFC` by default, or PCIe ECAM `0x000..0xFFC` when `allowExtendedConfig4k = true`.

### 4. `rw_memory` (`R84RwMemoryController`) — CRITICAL `write_hazard`
- **Physical `0x00000000` Write Hazard Fix (`0x6bbbbd` / `0x6bbd2d`):** Original `on_pushButton_2_clicked` invoked `RW_MMIO::Wr_MMIO(0, val)` / `Wr_MMIO64(0, val)`, both of which omitted `this->base_addr` and wrote directly to physical address `0x00000000`. `SafeHardwareWrite` routes **all** reads and writes through `r8MmioRead` / `r8MmioWrite` (`base + offset` with overflow guard) and blocks physical `0x0` unless `allowPhysicalZero = true`.
- **64-Bit Upper-32 Truncation Fix:** Original Linux `/dev/mem` `Write_MMIO64` zero-truncated the upper 32 bits. `SafeHardwareWrite` preserves the full 64-bit value (`width = 8`) and uses strict unsigned 64-bit hex parsing (fixing signed `QString::toLong(&ok, 16)` overflow for addresses `>= 0x8000000000000000`).

### 5. `rw_ecram` (`R84RwEcRamController` & `R84BoundedEcPortAdapter`)
- **Window Title Copy-Paste Fix (`0x6b69b1`):** Fixes `"RW IOPort"` to `"RW ECRAM"` in `SafeHardwareWrite` (`FaithfulElfReplay` preserves `"RW IOPort"` as a witness).
- **Stale Bank Cache Race Fix:** Passes explicit `bank` on every byte read/write (and `R84BoundedEcPortAdapter` explicitly selects bank register `0xFF` on every transaction), preventing silent misreads when another panel switches EC banks.
- **Arbitrated Access & Bounded Timeouts:** Wraps both `refresh()` and `write()` in `R8EcArbitrationGuard` (`stopEc()` / guaranteed `startEc()` on all exit paths including mid-bank errors), surfacing `resumeError` separately. `R84BoundedEcPortAdapter` replaces infinite `0x66`/`0x62` IBF/OBF spin-waits with `R8EcLimits`-bounded polling returning `-ETIMEDOUT`.

### 6 & 7. `rw_ocmb` & `rw_ocmb_gnr` (`R84RwOcmbController`)
- **Platform Routing & Verified Presets:** `r84SelectOcmbVariant(isGnrSp, isNvl, isSpr)` mirrors `MainWindow::actionRW_OCMB` (`0x907ca0`). Includes exact ELF preset tables:
  - Commands: **31** (`Client` / `Spr`), **33** (`GnrSp`, adding `0x12`/`0x13` SVID), **39** (`Nvl`, replacing `0x1C`/`0x1D` Favored Core and appending `0x2A`, `0x2B`, `0x30..0x33`).
  - Domains: **9** (`Client`), **11** (`Spr`), **10** (`GnrSp`, omitting `0x01`), **8** (`Nvl`, omitting `0x05`).
  - Completion table: all **22** named codes (`0x00..0x14`, `0x1F`) verbatim from jump table `0x16872ac` / `0x1687964`.
- **Bounded `RUN_BUSY` Polling (`-ETIMEDOUT`):** Replaces the infinite `while ((int32_t)edx < 0)` spin on MSR `0x150` bit 31 with `maxBusyPolls` + `R8Clock::delayUs(pollDelayUs)`, returning `-ETIMEDOUT` (or `-ECANCELED`) cleanly.
- **`cmd` Masking Before DomainID OR:** `SafeHardwareWrite` validates `cmd <= 0xFF`, `param1 <= 0x1F` (GNR/NVL) or `0xFF` (Client/SPR), `param2 <= 0x1FFF` (GNR/NVL) or `0xFF` (Client/SPR), and masks `(cmd & 0xFF)` in `r84EncodeOcmbEdx` so oversized `cmd` values can never bleed into `DomainID` bits `[12:8]` or `InstanceID` bits `[25:13]`.

### 8. `rw_biosmb` (`R84RwBiosMbController`) — CRITICAL Display & Timing Fixes
- **Verified Presets & Completion Table:** Includes all **34** BIOS/PCODE/VR commands, all **101** subcommands recovered from `rw_biosmb::rw_biosmb` (`0x6b2750`), Client (`9`) / NVL (`8`) Param2 domains, and all **11** named completion codes (`0x00..0x08`, `0x0A`, `0x15`) from jump table `0x1660270`.
- **GNR-SP `bool`-vs-Completion-Code Inversion Fix (`0x6b4f27` / `0x6b577b`):** Original `gnr_punit_pcie::{read,write}_BIOS_MAILBOX_DATA2` returned `bool` (`1` = success, `0` = failure/timeout) and `rw_biosmb` passed that `bool` straight into `parse_completion`, inverting success into `"Completion Code 0x1: ILLEGAL_CMD"` and failure/timeout into `"Completion Code 0x0: SUCCESS"`. `SafeHardwareWrite` decodes the true hardware completion byte `iface & 0xFF` from PCI config `0x194` and returns `-ETIMEDOUT` (`0x02: TIMEOUT`) when `RUN_BUSY` does not clear within `maxGnrBusyPolls`.
- **Non-GNR-SP Bounded `RUN_BUSY` Polling (`0x6b5131` / `0x6b5972`):** Replaces the blind `usleep(1000)` on MSR `0x607` / `0x608` with bounded `RUN_BUSY` (bit 31) polling on MSR `0x607` via `R8Clock`, eliminating stale MSR `0x608` reads and echoed-command-byte misdecoding on slow PCODE completions.

---

## Offline Registry Integration (`r84S01Actions()`)

`gui/core/r84_s01_rw_debug.h` exports:

```cpp
namespace octool { namespace core {
PanelActionTable r84S01Actions();
} }
```

This returns `PanelActionTable` **by value**, matching `board_panel.cpp::findR8PanelAction`'s `using RegistryFn = PanelActionTable (*)();` hookup signature with all 8 `editable = true` actions registered under `board = "global"`.

---

## Verification & Mutation Testing

Verified in [r84_s01_core_test.cpp](../gui/tests/r84_s01_core_test.cpp) (9 test groups covering hex parsing, all 8 tools, error/bounds/timeout/cancellation paths, mutation/replay hazard contrasts, and all 8 `r84S01Actions()` registry decoders) under both toolchains with zero warnings:

1. **MSVC 19.44 (`cl.exe` x64):** `/std:c++14` / `/W4 /WX` with `/FI.../test_assertions.h` linked against `.tmp-codex/core-r8/octool_core.lib`.
2. **Clang 23.1.7 (`llvm-mingw` `clang++`):** `-std=c++11 -Wall -Wextra -Werror -static -UNDEBUG` linked against `.tmp-codex/core-r8-clang/liboctool_core.a`.

All Windows test binaries are executed headless via `.tmp-codex/vm-probe/run_no_popup.py`.

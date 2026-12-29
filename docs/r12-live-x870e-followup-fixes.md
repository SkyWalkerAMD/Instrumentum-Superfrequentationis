# R12 X870E + Ryzen 9 9950X 复测实机修复记录（2026-12-29）

## 1. 复测背景与结果概览

在 `v2.0.1-r11` 上线并在同一物理 **ASUS ProArt X870E-CREATOR WIFI（BIOS 2604）+ AMD Ryzen 9 9950X（Granite Ridge `1Ah/44h`，Ubuntu 24.04 `6.8.0-31-generic`，SMT 关闭 16P/16L）** 进行全只读复测后，10 项测试中 7 项一次通过（`r9-amd-oc detect` / `percore-cppc` / `amdvf`、`r9-vrm-monitor vrmread` / `vrmread-am5`、`r9-am5-tuners refresh`、`r9-whea-monitor poll`），并实机验证了两根 16 GB DDR5-6000 UDIMM（`0xA2` / `0xA6`）与 Richtek PMIC5000（`0x92` / `0x96`）均可在 `SMBus PIIX4 port 0` 上完成实时读出。

本次复测同时暴露出 4 项深层实机行为，R12 对其逐一完成根因定位、修复与离线单元测试：

1. **Granite Ridge 原生 PM 表物理地址（`0x00000000734d8000`）x86/PAT `write-back` 冲突导致 `-11`（`-EAGAIN`）**
2. **ASUS ASP2206（`R8Vrm2206`）安全模式 VSOC 功率（1/16 W）与标准 PMBus `0x89`/`0x97` 输入遥测对齐**
3. **Richtek DDR5 PMIC5000 ADC 切换通道缺少转换稳定延迟导致 6 轨电压错位 1 格**
4. **D10 `spd-read` / `pmic-read` 增加 `--addr auto` 自动槽位发现（兼容 A2/B2 双条与任意 4 槽组合）**

---

## 2. 逐项根因与实现细节

### 2.1 Granite Ridge PM 物理地址 WB-Mapped Reserved DRAM 只读回退

- **实机现象**：`octool-cli amd-pm-native-read --cpu 0 --platform granite-ridge` 通过了 `SMU 98.87.0`（`0x00625700`）的 Version（`0x00620205` / `2452 B`）、Address（`0x00000000734d8000`）与 Transfer（`response=0x00000001`）握手，但在第一步物理内存读取（`phase="read", bytes_read=0`）返回 `-11`（`-EAGAIN`）；`register-read --space mmio --address 0x734d8000 --width 4` 复现 `-11`。
- **实机内核证据**：
  - `/proc/iomem` 显示 `6cd2f000-7353afff : Reserved`。
  - `dmesg` 记录 `x86/PAT: octool-cli:... map pfn expected mapping type uncached-minus for [mem 0x734d8000-0x734d8fff], got write-back`。
  - 主机重启后未重新 `modprobe octool_hwio`，`octool-cli` 回落到 `HWIO_BE_DIRECT`（`/dev/mem`）；而 `port/hal/octool_hwio.c` 以 `O_RDWR | O_SYNC` 打开 `/dev/mem` 请求 `UC-`，与内核对 `Reserved` DRAM 的现有 `WB` PAT 条目冲突，触发 `remap_pfn_range()` 返回 `-EAGAIN`；同时内核模块 `port/kmod/octool_hwio.c::mmio_read()` 仅调用 `ioremap()`（同样请求 `UC-`），在加载模块路径下遇到 WB 保留内存也会返回 `NULL`（`-ENOMEM`）。
- **双路径只读修复**（严格保持 `port/abi/octool_hwio_abi.h`、`port/hal/octool_hwio.{c,h}` SHA-256 锁定未变）：
  - [port/kmod/octool_hwio.c](../port/kmod/octool_hwio.c)：在 `mmio_read()` 中，当 `ioremap()` 返回 `NULL` 且内核版本 `>= 4.3.0`（避开 EL7 3.10 与无 `memremap` 桩测试，且避免误用 `defined(MEMREMAP_WB)` 枚举常量），回退至只读 `memremap(page_base, map_len, MEMREMAP_WB)`，对自然对齐地址执行单次宽度精确 `READ_ONCE()`（非对齐走安全 `memcpy()`），随后 `memunmap()` 释放。`mmio_write()` 严格保持仅允许 `ioremap()`，绝不向 WB 内存执行写映射。
  - [gui/platform/linux_hwio.cpp](../gui/platform/linux_hwio.cpp)：在 `LinuxHardwareBackend` 中新增惰性 `roMemFd_`（析构自动关闭）与 `readDirectMemWb()`（`open("/dev/mem", O_RDONLY | O_CLOEXEC)` 无 `O_SYNC` + `mmap(..., PROT_READ, MAP_SHARED, ...)` + 宽度精确非对齐安全 volatile 读）；仅当 `!r.write`、`hwio_backend_for(handle_, HWIO_FAM_MMIO) == HWIO_BE_DIRECT` 且 `hwio_mem_read()` 返回 `-EAGAIN`/`-EINVAL` 时触发；写操作永不进入该路径。

### 2.2 ASUS ASP2206（`R8Vrm2206`）安全模式遥测物理值对齐

- **实机与 ELF 对照**：
  - Page 0（VCore）`READ_POUT`（`(raw & 0x3ff) * 2` W）实测 `50 W` 与 `1.242 V × 40.5 A = 50.3 W` 精确吻合。
  - Page 1（VSOC）实测 `1.184 V × 12.125 A = 14.35 W`，但原版 ELF `_ZN7vrm22066get_p2Ev` 按 Linear11 解码原始寄存器值 `0x00E0`（指数 0，尾数 224）输出 `224 W`（实为 `1/16 W` 定点：`224 / 16 = 14.0 W`）。
  - 原版 ELF `_ZN7vrm22067get_iinEv` / `_ZN7vrm22067get_pinEv` 读寄存器 `0x8e` / `0x93` 并掩码 `& 0x7ff`，在标准 PMBus 下 `0x8e` 为 `READ_TEMPERATURE_2`，导致 `iin_a` 读出 `35`（实为 `35°C`）。
- **双模式实现**：
  - [gui/core/r8_bus_vrm.cpp](../gui/core/r8_bus_vrm.cpp)：
    - **`R8ExecutionMode::SafeHardwareWrite`**（实时监测默认模式）：Page 1（`loop_ == 1`）`0x96` 当 `(raw & 0xf800u) == 0u` 时按 `(raw & 0x07ffu) / 16.0` W 解码（存在非零指数时仍走标准 Linear11）；`getIin()` / `getPin()` 路由至标准 PMBus `0x89` / `0x97` 并按 Linear11 解码（`0xFFFF` 视为不支持并报 `0.0`，绝不回退读取 `0x8e` 温度寄存器）。
    - **`R8ExecutionMode::FaithfulElfReplay`**：完整保留原版 ELF `vrm2206` 逐指令行为（Page 1 `0x00E0 -> 224.0 W`、`getIin`/`getPin` 走 `0x8e`/`0x93` `& 0x7ff`）。
  - [gui/tests/r8_bus_vrm_core_test.cpp](../gui/tests/r8_bus_vrm_core_test.cpp) 与 [cli/tests/r9_d04_cli_test.cpp](../cli/tests/r9_d04_cli_test.cpp)：补充双模式断言、诱饵 `0x8e`/`0x93` 隔离校验与两项变异验证。

### 2.3 DDR5 PMIC5000 ADC 通道稳定延迟修复

- **实机数学实证**：在 Richtek PMIC（`0x92` / `0x96`）实测中，`vin_bulk_mv=0`，而 `v18_mv=1080`（`72 × 15 mV`），将原始采样值 `72` 乘回 `vin_bulk` 刻度 `70 mV/LSB` 恰好等于 `5040 mV`（`5.04 V` 标准 DDR5 输入电压），随后 `v10`/`swa`/`swb`/`swc` 依次整体后移 1 格 —— 证实在写 `R30` 切换 ADC 多路器后立即读 `R31` 读取到的是上一通道尚未刷新的旧值。
- **修复**：
  - [gui/core/r84_s06_ddr5_mem.h](../gui/core/r84_s06_ddr5_mem.h) & [gui/core/r84_s06_ddr5_mem.cpp](../gui/core/r84_s06_ddr5_mem.cpp)：为 `readPmicTelemetry()` 增加向后兼容默认参数 `unsigned adcSettleMs = 0u`；当 `adcSettleMs > 0u` 时，在 `R30` 写完后、读 `R31` 前等待首通道 `2 × adcSettleMs`（启用 ADC 位 7 的首次转换）与后续通道 `adcSettleMs`。
  - [cli/r9_d10_cmd.cpp](../cli/r9_d10_cmd.cpp) & [gui/r9_d10_ddr5_mem_widget.cpp](../gui/r9_d10_ddr5_mem_widget.cpp)：实时硬件读取路径传入 `adcSettleMs = 5u`（首通道 `10 ms` + 后 5 通道各 `5 ms` = `35 ms`），离线捕获与单测保持 `0u`。

### 2.4 D10 `spd-read` / `pmic-read` `--addr auto` 自动发现与 EXPO 1.1 边界说明

- **自动槽位发现**（[cli/r9_d10_cmd.cpp](../cli/r9_d10_cmd.cpp) & [cli/tests/r9_d10_cli_test.cpp](../cli/tests/r9_d10_cli_test.cpp)）：
  - 省略 `--addr` 保持向后兼容默认地址（`0xA0` / `0x90`）；显式传入 `--addr auto` 时自动扫描 `0xA0..0xAE`（SPD）或 `0x90..0x9E`（PMIC）。
  - `spd-read --addr auto` 自动读取首个响应槽位并在 `data.detected_addrs` 返回全部在位槽位列表；`pmic-read --addr auto` 自动读取全部在位 PMIC 到 `data.dimms` 并返回 `data.detected_addrs`；全槽无响应返回 `-ENXIO`。
- **AMD EXPO 1.1（`revision = 0x11`）保留说明**：实机 G.Skill 内存条 SPD 为 EXPO 1.1（`0x11`，CRC `0xa955` 通过），但 `gui/core/spd.cpp` 目前将 `revision == 0x11` 返回 `-ENOTSUP` 并受 6 处既有 R3/R4 钉死测试约束（`spd_core_test.cpp`、`cli/tests.cpp`、`cli/test_process.py`、`gui/platformpanels.cpp`），R12 保持原样不破坏既有基线测试，留待后续专门版本统一评估升级。

---

## 3. 本地验证与云端 CI 状态

- **本地静态 Clang 23.1.7（`-static -std=c++11 -O2 -Wall -Wextra -Werror`）**：
  - `r8_bus_vrm_core_test`：PASS（11 场景组 + 2 项 ASP2206 变异验证全通）
  - `r84_s06_core_test`：PASS（8 场景组、734 断言 + 延迟模拟验证全通）
  - `r9_d04_cli_test`：PASS（6/6 套件全通）
  - `r9_d10_cli_test`：PASS（619 检查全通，含 `--addr auto` 与 5 ms ADC 稳定时序校验）
  - `port/ci/validate-local.py`：PASS（`abi_unchanged_hal_fix_pinned: true`, `docs_links: pass`, `source_archive: deterministic`）
- **Linux 内核 Kbuild / QEMU / 11 发行版 / Qt5 GUI CI / 实机复测**：未运行，等 CI 与 `v2.0.1-r12` 实机复测。

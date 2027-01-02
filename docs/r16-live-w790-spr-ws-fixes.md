# R16 物理机 Xeon w7-2595X + Pro WS W790-ACE 253 命令只读验收与 12 切片全链路修复（2027-01-02）

## 1. `v2.0.1-r15` 物理 Xeon w7-2595X + Pro WS W790-ACE 253 命令纯只读全量验收（`dmesg` Δ = `0`）

在 `v2.0.1-r15`（提交 `7053f4717c9e82c55188f52ebbbec8e9f407741b`，标签 `v2.0.1-r15`，`2027-01-02T16:29:16+09:00`）全部 **6/6 GitHub Actions 工作流**（`portable core` `4/4`、`portability` `26/26`、`headless CLI` `13/13`、`R9 GUI Qt5 Tests` `3/3`、`R10 static analysis, sanitizer fuzz and selftests` `3/3`、`release` `1/1`，合计 `50/50` 绿灯、`47/47` 资产、`0` 份 `test-signed.ko`）发布并完成物理 AMD 9950X3D2 + ProArt X870E 8/8 复测（`dmesg` Δ = `0`）后，R16 于 **2027-01-02（Asia/Tokyo JST）** 首次在物理 Intel Xeon 工作站平台上完成了 EL8 三件套 RPM 全新安装与 **253 命令严格只读 13 域全量扫描**（接续 [R15 物理机满载验收、VRM 修复、安全守卫与 1:1 收口记录](r15-live-9950x3d2-vrm-guards-parity.md)）。

### 1.1 脱敏实机软硬件画像与部署基线

- **CPU**：**Intel(R) Xeon(R) w7-2595X**（Sapphire Rapids-WS Refresh，LGA 4677，CPUID `0x000806F8` / `06_8F` Stepping 8，微码 `0x2b000670`，**26C/26T**，L1d 48 KiB / L1i 32 KiB / L2 2048 KiB / L3 49920 KiB；在 26 核持续 `stress --cpu 26` 满载 `load ~26.5` 下锁定运行于全核 **`4800 MHz`**、Ring **`3200 MHz`**、Core VID **`1148 mV`**、PL1/PL2 `4095 W`、VCCIN VRM 实测 **`553 W`** / RAPL 封装实测 **`474.77 W`**）。
- **主板与 BIOS**：**ASUSTeK Pro WS W790-ACE**（`Rev 1.xx`），AMI BIOS **`2003`**（`07/09/2026`，SMBIOS 3.6.0）。
- **内存**：**64 GB**（`62 GiB` 可用）2× 32 GB Hynix **DDR5-6400 MT/s Registered ECC（RDIMM）**（`CPU0_DIMM_A1` 1R `HMCG84AHBRA478N`、`CPU0_DIMM_E1` 2R `HMCG88AHBRA478N`）。
- **PCI / 芯片组 / BMC / I2C**：`00:00.0` `8086:09a2`（VT-d，class `0880`），Uncore 总线 `00, 16, 4d, 84, bb, f2, fe, ff`（`fe:00.1` `8086:3251` UBOX/SCF/MEM BARs，`ff:1e.0..7` `8086:3258..325f` PCU CR0..CR7）；W790 PCH `00:1f.4` `8086:7aa3` SMBus（**BAR4 = `0x0780`**，BAR0 MMIO = `0x200000403000`）；ASPEED VGA `1a03:2000` + IPMI `1a03:2402`；AQC113 10G + I226-LM 2.5G；I2C 适配器 `i2c-0` AST、`i2c-1` I801 @ `0780`、`i2c-2/3` DesignWare（`i2c-dev` 未加载）。
- **OS 与部署验证**：**Rocky Linux 8.10**，内核 `4.18.0-553.el8_10.x86_64`，SecureBoot 关闭，lockdown `[none] integrity`。经 `/mnt/` 上传 `v2.0.1-r15` EL8 三件套 RPM（`octool-hwio-dkms`、`octool-cli`、`octool`，3/3 双端 `sha256sum` MATCH），`dnf install -y` 零卸载、零 DKMS 告警完成编译，`modprobe octool_hwio` 正常加载 `/dev/mydev`（major 237，模块加载按预期新增 3 行 `dmesg` `10352 -> 10355`）。
- **安全门禁与结果**：全过程遵循非空闲严格零硬件写入红线，未触碰 26 核压力负载；**253 命令** 全量扫描 **`dmesg` Δ = `0`（`10355 -> 10355`）**；Desktop GUI 冒烟 **PASS**（`ldd` **`68/68`** 动态库零缺失、`octool --diagnose` `rc=0`、`QT_QPA_PLATFORM=offscreen timeout 8` -> `EXIT=124`，`0` 崩溃/段错误）。

### 1.2 253 命令全量只读扫描矩阵（`dmesg` `10355 -> 10355`，Δ = `0`）

| 域 / 分组 | 执行数 | `rc=0` | `rc=2` | `rc=3` | 实机关键发现 |
| --- | ---: | ---: | ---: | ---: | --- |
| 核心基础（`diagnose`/`inventory`/`cpu`/`r9-parity`/`r8-actions`） | 7 | 5 | 2 | 0 | **PASS**：DMI/hwmon/26 CPU/亲和性/27 项对齐目录全绿 |
| 遗留 Intel 命令（`intel-read`/`thermal`/`uncore`/`register-read`/`06_B7` 套件） | 43 | 6 | 20* | 17 | `intel-read`（PL1/PL2 4095 W, HWP 48/48）、`thermal`（100 °C）、`uncore`（32/32）、`register-read` **PASS**；12 条 `06_B7` 门控命令返回 `-95`（`*` 含未传 `--cpu 0` 的初始探查调用） |
| AMD 负向守卫（遗留 + `r9-amd-oc` + `sbrmi`） | 35 | 1 | 12* | 22 | 17 条遗留 AMD 命令均干净 `-95 (-ENOTSUP)`；**缺陷**：`r9-amd-oc`（`percore-cppc`/`clkstretch`/`amdvf`）与 `sbrmi` 返回 `-5 (-EIO)` 而非 `-19 (-ENODEV)`，`detect` 在 26 核 Intel 误报 `ccx_count: 7` |
| D01 Board / Sensor / RGB | 7 | 6 | 0 | 1 | `dram-rgb probe` 命硬编码 `0xefa0` 报 `-16 (-EBUSY)`；`gpt-mb probe` 在 Intel 执行 AMD Strix Halo 探测；`mount-compass`/`force-sensor` 在未装配 EC Bank 误报 `rc=0` |
| D02 OS-Dev（`whea`/`arc`/`cryo`/`serial`） | 5 | 3 | 0 | 2 | `arc-monitor` 干净 `-2`（`process_exit_avoided:true`）；`cryo`/`serial` 正常；**缺口**：`whea-monitor poll` 报 `0` 错误，漏报 `dmesg` 中 129+ 组实机 `APEI/EDAC skx MC0` ECC 纠错日志 |
| D03 `r9-rw-debug` | 13 | 12 | 0 | 1 | `pci-read`、`msr-read`（`198/1ad/1ae/1fc/64f`）、`ecram-read`（Banks 0–4）、`ocmb-read`（`0x01/02/10/11` -> **Core 48x / 1148 mV, Ring 32x / 1154 mV**）**PASS**；`biosmb-read` 报 `-5`/`-22`（需 SPR PCU CR1） |
| D04 VRM & Board-VRM | 14 | 6 | 0 | 8 | `vclamp`/`fan-read --all`（`0x0295`, 53 °C）**PASS**；**`vrmread`/`vrmread-free`/`asusvrm` 因 `checkVrm()==0` 全部 `-19`**（实机 `0xbc`/`0xbe` 在位）；**`vrmread-ecram` 双 8-bit 回绕**（`4 A / 42 W` vs 实测 `258.5 A / 553 W`） |
| D05 Eng Bus & FlashEC | 44 | 42 | 1 | 1 | `ecsmb scan` P1（`0x18,0x22,0xbc,0xbe,0xd2`）与 P2（`0x3a,0x5a,0x70,0xa0..0xae`）、`nct-sio poll`（`0x0b00`, VCORE 1072 mV, 53 °C）、`flashec status` **PASS**；**`pchsmb scan` 硬编码 `0xefa0`（0 设备）vs `--io-base 0x0780`（`0x88` PASS）**；`peci`/`fivr` 静默伪 `rc=0` |
| D07 `r9-intel-ctl` | 6 | 4 | 0 | 2 | **缺陷**：`launch-audit --live` 将 `0x09a2`/`06_8F` 误判为 `is_gnr_sp:true`（`core_count: 8`）；`z790-timings-adl`/`z790-adl-report` 在 W790 误报 `rc=0`；`nvl-status`/`gnr-vidtable` 报 `-5`（`w790-refresh` 因会探缺失 `0xc4` 在只读扫测中跳过） |
| D08 `r9-intel-xoc-pm` | 20 | 11 | 1 | 8 | `pm0`/`pm2`/`pm3`（`ucode 0x2b000670`, `ocmb1c`, `4800 MHz / 1148 mV / 48–54 °C`）、`perfbias`（`intel`/`arl`）、`perf-metrics`、`hgs probe`（`supported:false`）、`arc-oc`（`-19`）、`hedt-tools` **PASS**；**缺陷**：`pm0` `package_power_w` 恒为 `0`（即使 `--ticks 2`） |
| D09 `r9-octvb-vf` | 14 | 12 | 0 | 2 | `vf-trace` 与 `vf-read --read-telemetry`（`4800 MHz / 1148 mV`, `bclk 100`）**PASS**；**缺陷**：`oc-gate` 默认 `gen:nvl` 读 `capid0b:0` 在 4.8 GHz 超频机上误报 `"OC Dis!"`；`vf-read` 静默返回 `rc=0, points:[]` |
| D10 `r9-ddr5-mem` | 18 | 7 | 1 | 10 | `spd`/`pmic`/`rcd`/`ckd` 在 `mb-smb`/`ec-smbus` 未见 RDIMM（后证为 BIOS SAI 锁定 CPU I3C，且审出 **`rcd` 扫 `ec-smbus` 向在位 VRM `0xBC`/`0xBE` 写 `0x80=0x00` P0 安全缺陷**）；`memtime` `-19`；**`dimm-flex` 读 EC Bank 1 哨兵 `0x93` 误报 `147 °C`** |
| D11 `r9-ui-util` | 4 | 4 | 0 | 0 | `intel-temp-freq`（26C `4800 MHz`, avg 51 °C / max 59 °C）、`affinity-list`、`vclamp-monitor`（`Pro WS W790-ACE`）**PASS**；**缺陷**：`pf-monitor --live-msr` 混入硬编码假占位 VRM（`1250 mV / 150 W / 50 °C`, `vrm_code: 2`） |
| D12 / D13（`db-query`/`bt`/`i3c`） | 10 | 7 | 2 | 1 | `hedt-query`、`diesense`、`eff-eval`、`bt-remote`、`i3c` 目录 **PASS**；`intelvf`/`intel-client` `--apply` 门禁 `-22` 正常 |
| Desktop GUI 冒烟 | 3 | 3 | 0 | 0 | **100% PASS**：`ldd` **`68/68`** 库（0 缺失）、`octool --diagnose` `rc=0`、`QT_QPA_PLATFORM=offscreen timeout 8` -> `EXIT=124`（`0` 崩溃） |

---

## 2. R16 根因实证与 Core + CLI + GUI 全链路修复（共享底座 + 12 并行切片）

### 2.0 共享安全守卫与惰性传输底座

在 [gui/core/r8_hw_transport.h](../gui/core/r8_hw_transport.h) 与 [gui/core/r9_live_transport.h](../gui/core/r9_live_transport.h) / [gui/core/r9_live_transport.cpp](../gui/core/r9_live_transport.cpp) 中落地 R16 跨切片共享底座（保持构造期 **0 硬件 I/O** 与既有离线/mock 测试 100% 兼容）：

- **对称 AMD 专属守卫 `r8RequireAmdCpu` / `r9RequireAmdLiveHost`**：查询 CPUID leaf `0`，放行 `AuthenticAMD`、`HygonGenuine` 以及未实现/全零离线 mock，对任何非 AMD 宿主机（如 `GenuineIntel`）立即返回 **`-ENODEV`（`-19`）** 且 **0 次硬件访问**。
- **Intel 世代守卫 `R8IntelGenMask` + `r8RequireIntelGen` / `r9RequireIntelLiveGen`**：定义 `kIntelGenRkl`（`06_A7`）、`kIntelGenAdlRpl`（`06_97/9A/BE/B7/BA/BF`）、`kIntelGenSpr`（`06_8F`）、`kIntelGenEmr`（`06_CF`）、`kIntelGenArl`（`06_C5/C6/B5`）、`kIntelGenGnr`（`06_AD/AE`）与 `kIntelGenNvl`（面向未来规则：所有已知预 NVL Family 6 型号 `<= 0xCF` 或 `0xDD` 均拒绝匹配 `kIntelGenNvl`，未知新 Intel 硅片允许通过）。先调 `r8RequireIntelCpu`，再检查 CPUID leaf `1`（mock 未填充 `EAX == 0` 时直接放行）。
- **惰性 PCH SMBus 发现 `ensureMbSmb()` 与 `dmiBoardName`**：在 `R9LiveTransportBundle` 新增 `mbSmbDiscovered`（搭配与 `ensureAmdFchSmb()` 对称的 `ensureMbSmb()`，保留既有 `mbSmbConcrete` 轮询/重试/执行模式配置，构造期零 I/O）与 `dmiBoardName`（Linux 由 `attachLinuxR9Devices()` 复用 `readLinuxDmiBoardName("/sys")` 填充）；并在 `R8VrmFamily` 新增 `Vrm152c` / `Vrm1528`。

---

### 2.1 [P0] PCH SMBus 动态 BAR4/BAR0 发现（`ensureMbSmb`，根治 `0xefa0` `-16 -EBUSY`）

- **ELF 与实机根因**：原版 ELF `MB_SMB::MB_SMB`（`0x4c7b70`）硬编码 `ioBase = 0xefa0`，仅对 NVL（`8086:6e23`）与 ARL（`8086:7f23`）解析 BAR0 MMIO；移植层 `R8MbSmbTransport::discover()` 存在同样局限，且所有实时 CLI/GUI 调用点从未触发 `discover()`。在 Pro WS W790-ACE 上，PCH `00:1f.4`（`8086:7aa3`，class `0x0C05`）实际 **BAR4 = `0x0780`**（BAR0 MMIO = `0x200000403000`），读取未映射的 `0xefa0` 返回全 `0xFF`（`INUSE_STS|BUSY`），导致 `dram-rgb`、`rcd-errors` 报 `-16 (-EBUSY)` 及 `pchsmb scan` 0 设备（手动 `--io-base 0x0780` 立即扫出 `0x88`）。
- **Core 修复（[gui/core/r8_bus_vrm.cpp](../gui/core/r8_bus_vrm.cpp)、[gui/core/r9_live_transport.cpp](../gui/core/r9_live_transport.cpp)）**：
  - `R8MbSmbTransport::discover()` 保留 `isNvl || isArl` 既有分支不变；在 `!isNvl && !isArl` 通用分支中读取 PCI `00:1f.4 +0x00`（`vid == 0x8086 && did != 0xffff`），并**严格要求 `+0x08` class `((classRev >> 16) & 0xffff) == 0x0c05`**（100% 守护 `r8_bus_vrm_core_test.cpp` 既有 `0xefa0` mock）。读取 `+0x04` 判断 `ioEn`/`memEn`：`0x6e23`/`0x7f23` 优选 64 位 BAR0 MMIO；其余 Intel PCH（如 `0x7aa3`/`0x7a23`/`0x51a3`）优选 BAR4 I/O（`+0x20` `(bar4 & 0xffe0)` 在 `1..0xff00` -> W790 自动识别 **`0x0780`**），失败再尝试 64 位 BAR0 MMIO，最后回退 `PortIo 0xefa0`。
- **跨 6 域懒接入（零构造 I/O，显式 `--io-base`/`--smbus-*` 覆盖优先）**：
  - **D01**（[cli/r9_d01_cmd.cpp](../cli/r9_d01_cmd.cpp)、[gui/r9_d01_live_panels_widget.cpp](../gui/r9_d01_live_panels_widget.cpp)）：`r9-dram-rgb` Intel PCH SMBus 路径。
  - **D04**（[cli/r9_d04_cmd.cpp](../cli/r9_d04_cmd.cpp)、[gui/r9_d04_board_vrm_widget.cpp](../gui/r9_d04_board_vrm_widget.cpp)）：`createLiveVrm` `useMbSmb` 与 `nvl-mb` Mode C `--vzedc`。
  - **D05**（[cli/r9_d05_cmd.cpp](../cli/r9_d05_cmd.cpp)、[gui/r9_d05_board_eng_widget.cpp](../gui/r9_d05_board_eng_widget.cpp)）：`pchsmb` 与 `legacy-vrm ir3520-pch`。
  - **D06**（[cli/r9_d06_cmd.cpp](../cli/r9_d06_cmd.cpp)）：`cpufunctions` 与 `tr5-fallback` 非 AMD 回退路径。
  - **D08**（[cli/r9_d08_cmd.cpp](../cli/r9_d08_cmd.cpp)）：`makeCliVrmController --vrm-bus mb-smb`。
  - **D10**（[cli/r9_d10_cmd.cpp](../cli/r9_d10_cmd.cpp)、[gui/r9_d10_ddr5_mem_widget.cpp](../gui/r9_d10_ddr5_mem_widget.cpp)）：`selectSmbusTransport`、`handleSpdRead`/`Write`（自动传递 `ioBase`/`mmioBase` 至 `IntelPchSpd5118Transport`）及 GUI 未改默认 `"0xEFA0"` 自动改用发现基址。

---

### 2.2 [P0] `checkVrm()` `0x0f` 修复、Infineon `R8Vrm152c`/`R8Vrm1528` 与 W790 EC Bank 4 双 8-bit 回绕解包（`D04`）

#### (1) `checkVrm()` `0x0f` 1 字节错位修复（[gui/core/r8_bus_vrm.cpp](../gui/core/r8_bus_vrm.cpp)）

- **实机与 ELF 实证**：Pro WS W790-ACE EC-SMBus Port 1 块读（EC 邮箱 opcode **`0x0b`**）`0xbe` 寄存器 `0xad` 返回 **`["0x03", "0x8c", "0x00", ...]`**（SMBus 块长度字节 `0x03` 位于 `[0]`，Infineon XDPE152C4 `IC_DEVICE_ID = 0x8c` 位于 `[1]`；`0xbc` 返回 `["0x03", "0x8a", "0x00", ...]` 即 XDPE15284）。原移植层存在双重缺陷：调用 `readBlock()` 发出 opcode `0x31`（非 `0x0b`）且仅读 1 字节检查 `adBuf[0] == 0x8c`，导致 W790 恒返回 `vrmCode = 0`，拖垮 `vrmread`/`vrmread-free`/`asusvrm`。
- **修复**：在 `R8EcArbitrationGuard` 保护下优先通过 `R8EcSmbusTransport::readSmbusBlock(0xbe, 0xad, adBuf, 2)`（opcode `0x0b`，抽象 mock 回退 `readBlock(..., 2)`）读取 2 字节，接受 `adBuf[0] == 0x8c || (adBuf[0] >= 0x01 && adBuf[0] <= 0x04 && adBuf[1] == 0x8c)`（兼容实机 `[0x03, 0x8c]` 与历史 mock `[0x8c, 0x00]`，拒绝 `[0xff, 0x8c]`），正确返回 `vrmCode = 0x0f, typeId = TypeVrm152c, family = Vrm152c`。

#### (2) Infineon `R8Vrm152c`（`0x05f0`, `0xbe`）与 `R8Vrm1528`（`0x05f8`, `0xbc`）及 4 轨 W790 自动布局

- **核心控制器与实机金向量（[gui/core/r8_bus_vrm.h](../gui/core/r8_bus_vrm.h)、[gui/core/r8_bus_vrm.cpp](../gui/core/r8_bus_vrm.cpp)）**：对照 ELF 工厂跳表实现 `R8Vrm152c`（`TypeVrm152c = 0x05f0`, `vrmCode 0x0f`, 默认 `0xbe`）与继承子类 `R8Vrm1528`（`TypeVrm1528 = 0x05f8`, `vrmCode 0x10`, 默认 `0xbc`），并接入 `R8VrmFactory::createByTypeId` / `createByVrmCode`：
  - **PMBus 遥测**：全 16 位无符号 Linear16 `READ_VOUT`（`0x8b`，按 `VOUT_MODE 0x20` 标定、默认 `exp=-9`）与标准 Linear11（`0x8c` Iout、`0x96` Pout、`0x8d` Temp、`0x89` Iin、`0x97` Pin）；针对 `READ_VIN`（`0x88`）ELF 单位怪癖，`SafeHardwareWrite` 输出 mV（`raw * 1000.0`），`FaithfulElfReplay` 保持 V。实机读值精确吻合：
    - **`0xbe` Page 0（XDPE152C4 VCore_1.8V）**：`0x0446 -> 2136.72 mV`、`0xfa05 -> 258.5 A`、`0x0229 -> 553.0 W`、`0x0033 -> 51.0 °C`、`0xd306 -> Vin 12.09375 V (12093.75 mV)`、`0xe2fc -> Iin 47.75 A`、`0x023b -> Pin 571.0 W`（效率 `553 / 571 = 96.8%`）。
    - **`0xbc` Page 1（XDPE15284 EHV_1.8v）**：`0x039a -> 1800.78 mV`、`0xba00 -> 1.0 A`、`0xbb80 -> 1.75 W`、`0x0024 -> 36.0 °C`、`0xd30a -> Vin 12.15625 V`、`0xa200 -> Iin 0.125 A`、`0xb380 -> Pin 0.875 W`。
  - **控制方法（`asusvrm` 1:1 对齐）**：平衡 `R8EcArbitrationGuard` 下的 `rd_vcore`/`wr_vcore`（`0xcd` 4 字节 MFR 协议，含 `vrm1528` P0 FAON `250 + 5*(code-1)`）、有符号 `0x23` `VOUT_CAL_OFFSET`（对称远离零舍入）、`0x28` L1–L8 负载线 + 20 B `0xf2[10..13]` 补丁、`0x46` OCP（上限 `3071`）、`disableOcp`（`vrm152c` 6 寄存器 vs `vrm1528` `0x46`）及 `0x2b`/`0x24` VMin/VMax。
- **D04 CLI / GUI 与 W790 4 轨自动布局（[cli/r9_d04_cmd.cpp](../cli/r9_d04_cmd.cpp)、[gui/r9_d04_board_vrm_widget.cpp](../gui/r9_d04_board_vrm_widget.cpp)）**：接入 `vrm152c`/`xdpe152c4`/`0x05f0`/`0x0f` 与 `vrm1528`/`xdpe15284`/`0x05f8`/`0x10`；当 `vrmread-free` 自动探测到 `chk.vrmCode == 0x0f` 时再探 `0xbc`，命中则自动配置 4 轨 `{0x5f0, 0x5f0, 0x5f8, 0x5f8}`（`VCore_1.8V, FIVRA_1.8V, FAON_1.0v, EHV_1.8v`），未命中则配置 2 轨 `{0x5f0, 0x5f0}`，干净跳过 Pro WS W790-ACE 缺失的 `0xc4`。

#### (3) W790 `vrmread-ecram` Bank 4 双 8-bit 回绕解包（`W790EcramWrapHint`）

- **实机与数学混叠实证**：实机 Bank 4 `0x10..0x1f` 原始字节为 `00 2E E0 07 D0 10 68 00 33 00 03 08 58 00 2A 00`——`0x17..18`（`51 °C`）与 `0x1b..1c`（`2136 mV`）准确，但 **`0x19..1a`（`iout = 3/4 A` vs `258.5 A`：`260 mod 256 = 4`）与 `0x1d..1e`（`pout = 42 W` vs `553 W`：`554 mod 256 = 42`，2× 回绕）均被 W790 EC 固件截断为 `uint8_t`**（穷扫 ELF 36 处 `Rd_ECRAM(4)` 证实无隐藏高字节）。与 R15 AM5 仅 `pout` 回绕不同，双字段回绕在 `V = 2.000 V` 时满足 `(I + 256k) * 2 = P + 512k ≡ P (mod 256)`，纯 Bank 4 存在数学混叠无法自消歧。
- **修复（[gui/core/r84_s02a_board_vrm.h](../gui/core/r84_s02a_board_vrm.h)、[gui/core/r84_s02a_board_vrm.cpp](../gui/core/r84_s02a_board_vrm.cpp)、[cli/r9_d04_cmd.cpp](../cli/r9_d04_cmd.cpp)、[gui/r9_d04_board_vrm_widget.cpp](../gui/r9_d04_board_vrm_widget.cpp)）**：新增只读 `detectW790Vrm152cForEcram()` 读取 `0xbe` P0 `0x8c`/`0x96` 作为 `W790EcramWrapHint` 传入 `pollVrmEcramRail()` / `VrmReadFreeEcramView::poll()`（向后兼容尾参）：`SafeHardwareWrite` 下精确解包 `4 -> 260 A`、`42 -> 554 W` 并标记 `"W790-ECRAM-8BIT-WRAP"`（`raw > 0x00ff` 未来 BIOS 自动跳过、`< 240` 低载旁路、彻底消除 `2.000 V` 混叠）；`FaithfulElfReplay`（`--mode replay`）保留原始 BE16 `4 A / 42 W` 并保留标签；CLI JSON 增发 `"w790_ecram_pmbus_unwrap"`，GUI 保持零构造 I/O。

---

### 2.3 [P0] DDR5 RCD VRM 硬件安全修复、SPR-WS IMC 拓扑、`dimm-flex` 守卫与 I3C 诊断（`D10`）

- **P0 硬件安全修复——杜绝 `discoverDdr5RcdAddresses()` 写坏在位 W790 CPU VRM（[gui/core/r84_s06_ddr5_mem.h](../gui/core/r84_s06_ddr5_mem.h)、[gui/core/r84_s06_ddr5_mem.cpp](../gui/core/r84_s06_ddr5_mem.cpp)、[cli/r9_d10_cmd.cpp](../cli/r9_d10_cmd.cpp)、[gui/r9_d10_ddr5_mem_widget.cpp](../gui/r9_d10_ddr5_mem_widget.cpp)）**：
  - 实机审计发现 `discoverDdr5RcdAddresses()` 原先对 `0xB0..0xBE` 循环执行 **`bus.writeByte(addr, 0x80, 0x00)`**——当用户在 W790 指定 `--bus ec-smbus` 时，`0xBC`/`0xBE` 是正在 553 W 供电的 Infineon CPU VRM，竟向两颗主 VRM 写入了 `0x80=0x00` 并误报为 DDR5 RCD。
  - **修复**：为 `discoverDdr5RcdAddresses()` 增加尾参 `S06ExecutionPolicy policy = S06ExecutionPolicy::SafeHardwareWrite`，安全模式下改用严格只读 `bus.probeAddress(addr) == R8BusProbeStatus::Hit`（**0 次 SMBus 写入**；仅 `FaithfulElfReplay` 保留旧 `writeByte`）；同时在 CLI 与 GUI 拒绝 `rcd-read`/`rcd-write`/`rcd-errors` 走 `--bus ec-smbus`（含 GUI `EC_SMBUS` / 仅 EC 回退），直接返回 `-ENODEV`、`hardware_accessed: false`、**0 次 EC-SMBus 操作**。
- **SPR-WS（`06_8F`）/ EMR（`06_CF`）只读 IMC 拓扑（`readSprImcTopology()`）**：
  - 实机探查 `fe:00.1`（`8086:3251`）：`0xD0 = 0x000001bf`（`MMIO_BASE = 0xdf800000`），`0xD8..0xE4` 映射 4 路 `MEM0..3_BAR`——实测 **MC0 (`0xdfa80000`)** `DIMMMTR +0x2080c = 0x00028091`（在位 **1R**）与 `MCMTR +0x20ef8 = 0x00300f0d`（ECC 开启）、**MC1 (`0xdfb00000`)** 全 `0xffffffff`（时钟门控空槽）、**MC2 (`0xdfb80000`)** `DIMMMTR +0x2080c = 0x00009190`（在位 **2R**）与 `MCMTR = 0x00300f0d`、**MC3 (`0xdfc00000`)** 空。SPR 主时序 CSR 属 NDA 寄存器且原版 ELF 无对应类，严格不臆造。
  - **修复**：新增只读 `readSprImcTopology()`（自动扫 `{0xFE, 0x7E, 0x3E, 0x1E}:00.1` `8086:3251`，解码 `MEM0..3_BAR`/`DIMMMTR`/`MCMTR`，跳过 `0xffffffff` 时钟门控 MC）；CLI/GUI 拒绝在 SPR-WS/EMR 上执行 `--platform nvl|arl|gnr` 及 `--sagv-read`/`--sagv-set`/`--trdpden`（`-ENODEV`, 0 MCHBAR/MMIO 读），新增只读 `--platform spr`（写返回 `-EOPNOTSUPP`）并将 `--platform auto` 自动路由至 `mode: "live-spr-imc-topology"`（`timings_supported: false`，准确上报 `1R`/`2R` + ECC），GUI 下拉追加索引 5 `"SPR-WS / EMR (IMC Topology, RO)"`。
- **`dimm-flex` 双层守卫（根治 W790 伪 `147 °C`）**：实机证实 W790 EC Bank 1 `0x0D = 0x93`（`147`）是未装配温度哨兵（`0x00..0x03`/`0x0A..0x0D` 均同值），原默认 `--gen nvl` 误报 `rc=0, 147 °C`。现于 CLI `handleDimmFlex` 与 GUI `readDimmFlexLive`/`applyDimmFlexLive`（写入后于确认弹窗）在 `r9RequireIntelLiveHost` 之后叠加 **`r9RequireIntelLiveGen(kIntelGenAdlRpl | kIntelGenArl | kIntelGenNvl)` + PCI `00:00.0` `0x09A0..0x09B0` 双层拦截**（`-ENODEV`, `hardware_accessed: false`, 0 EC 读写），并将默认 `--gen` 改为 `auto` 按 CPUID leaf 1 分派（离线 `--csv`/`--file`/`--capture` 保持豁免）。
- **SPR-WS CPU 内部 I3C BIOS SAI 锁定明确诊断**：实机证实 W790 PCH `0x0780` 仅含 `0x88`、EC Port 2 `0xa0..0xae` 全 `0xff` 为未编程 24C16 8 页板载 EEPROM 而非 DIMM SPD，且 `fe:00.1` 内部 4 路 CPU I3C 控制器（`0xdfa3c000/3e000/44000/46000`）全部读回 `0x00000000`（BIOS `2003` POST 后 SAI 锁定）。当 `spd-read`/`pmic-read`/`pmic-raw`（`--addr auto`）或 `ckd-read`/`rcd-read`（`--discover`）在 SPR-WS/EMR/GNR 发现 0 设备时，CLI 与 GUI 明确提示该硬件隔离原因。

---

### 2.4 [P0] `detectGnrSpR8()` `06_8F` 修复、D07/D08/D04 Intel 世代守卫与 `w790-refresh` 可选 `0xc4`

- **`detectGnrSpR8()` `06_8F` 修复与 `launch-audit --live` 真实 26 核（[gui/core/r8_route_actions.h](../gui/core/r8_route_actions.h)、[gui/core/r8_route_actions.cpp](../gui/core/r8_route_actions.cpp)、[cli/r9_d07_cmd.cpp](../cli/r9_d07_cmd.cpp)、[gui/r9_d07_intel_ctl_widget.cpp](../gui/r9_d07_intel_ctl_widget.cpp)）**：
  - 原版 ELF `isit_gnr_sp`（`0x39b1e0`）对 `00:00.0` `[0x09a0..0x09b0]` 未查 CPUID，将 ICX/SPR/EMR/GNR 共用的 `8086:09a2` 误判为 GNR-SP（`intel_ctl5`）且默认 `core_count: 8`。现保持 3 参 `detectGnrSpR8` 黄金测试兼容并新增可选第 4 参 `cpuidLeaf1Eax = 0u`：`06_8F`/`CF`/`6A`/`6C` 返回 `false`，`06_AD`/`AE` 返回 `true`。CLI `launch-audit --live` 与 GUI 新增 `Probe Live Host` 按钮（零构造 I/O）读 CPUID leaf 1、`0x1F`/`0x0B`（Linux `sysconf(_SC_NPROCESSORS_ONLN)` 回退）与 `8086:3251`，在 Xeon w7-2595X 上准确返回 `gnr_sp_r8: false`, `is_gnr_sp: false`, `core_count: 26`, `intel_hedt_id: 0`, `target_class: "intel_ctl2"`。
- **`z790-timings-adl` / `z790-adl-report` 拒绝 W790 `0x09a2`（[gui/core/r8_intel_gaps.cpp](../gui/core/r8_intel_gaps.cpp)、D07 CLI & GUI）**：
  - `executeZ790TimingsAdl` 新增前置 `r8RequireIntelGen` + 非零 `00:00.0` 桥片 DID 白名单（拦截 `0x09a2`/`0x09a0..0x09b0`/`0xD700..0xD740`，0 次 MMIO 读）+ `SafeHardwareWrite` `reg48 == 0 || 0xffffffff` 拒绝（彻底消除读 `0xfed10000` 全 `0xFF` 伪造 `TCL 127, tRFC 8191, tREFi 262143`）；`formatZ790AdlTimingsReport` / `executeZ790AdlTimingsEdit` / `{save,load}Z790AdlMemProfileCsv` 新增 `kIntelGenAdlRpl` 守卫与非零 OCMB 完成码 `(edx & 0xff) != 0 -> -ENODEV`（杜绝 44 行全零假 `rc=0`）。
- **D07 / D08 / D04 Intel 世代守卫（`-5 -EIO` -> `-19 -ENODEV`, `hardware_accessed: false`, 0 硬件操作）**：
  - **D07**（[gui/core/r84_s04a_intel_ctl.cpp](../gui/core/r84_s04a_intel_ctl.cpp)、[cli/r9_d07_cmd.cpp](../cli/r9_d07_cmd.cpp)、[gui/r9_d07_intel_ctl_widget.cpp](../gui/r9_d07_intel_ctl_widget.cpp)）：`NovaLakeCpu` 全部 9 项实时方法与 `nvl-status`（`kIntelGenNvl`；`--lvr-only`/`--capture` 豁免）；`rdCorePllRatioVoltageNew` 与 `gnr-vidtable --live`（`--is-nvl ? kIntelGenNvl : (kIntelGenGnr | kIntelGenNvl)`）。
  - **D08**（[gui/core/r84_s04b_xoc_pm_tools.cpp](../gui/core/r84_s04b_xoc_pm_tools.cpp)、[cli/r9_d08_cmd.cpp](../cli/r9_d08_cmd.cpp)、[gui/r9_d08_xoc_pm_widget.cpp](../gui/r9_d08_xoc_pm_widget.cpp)）：`rdCorePllRatioVoltageNew` 门控 `Gnr|Nvl`（确保 `pm2`/`pm3` 在 `06_8F` 干净回退 `MSR 0x198` 不触碰 `MSR 0x196`）、`perfbias --family gnr-sp`（`kIntelGenGnr`，保留 `intel`/`arl`）、`{adl,arl,gnr,nvl}-xoc`（各自精准世代掩码；`--capture`/`save-profile`/非 `--apply` `load-profile`/`predict-r23`/`arc-oc` 豁免）及 `writeNvlOcTurboRatioLimitsOcmb`（`kIntelGenNvl`）。
  - **D04**（[cli/r9_d04_cmd.cpp](../cli/r9_d04_cmd.cpp)、[gui/r9_d04_board_vrm_widget.cpp](../gui/r9_d04_board_vrm_widget.cpp)）：`adl-mb`（`kIntelGenAdlRpl`）、`arl-mb`（`kIntelGenArl`）、`nvl-mb` 全部 4 模式（`kIntelGenNvl`），保留 AMD 诊断在前与 GUI 写入确认在前。
- **`w790-refresh` 优雅兼容缺失 `0xc4`（`MC_VCCD`）（[gui/core/r8_intel_gaps.h](../gui/core/r8_intel_gaps.h)、[gui/core/r8_intel_gaps.cpp](../gui/core/r8_intel_gaps.cpp)、D07 CLI & GUI）**：
  - 新增 `W790LabelReading::available` 与 `W790RefreshResult::mcVccdPresent`（均默认 `true`）。在 `SafeHardwareWrite` 下先执行 `smbus.probeAddress(0xc4u)`：返回 `Miss`（Pro WS W790-ACE 缺失 `0xc4`）则设 `mcVccdPresent = false`、跳过向缺失从机写页 `0x20` 并继续发布完整 16 条标签（`labelsUpdated == 16`, `labels[5..15]` 索引不变，`labels[4]` `MC_VCCD` 标 `available = false, value = 0, display = "N/A"`）；返回 `BusError` 维持 fail-closed `-EIO`（`abortedAtReadIndex = 7`, `labelsUpdated = 0`）；`FaithfulElfReplay` 与 R6/R7 黄金测试零改动。

---

### 2.5 [P1] 对称 AMD 专属实时 `-ENODEV` 守卫（`r8RequireAmdCpu` / `r9RequireAmdLiveHost`）

镜像 R15 Intel 守卫，覆盖全部 4 个含 AMD 专属实时路径的域（CLI 置于 `hw.acquire` 之后、返回退出码 3 / `-19 -ENODEV` / `hardware_accessed: false` / `cpu_vendor` / 0 硬件操作；GUI 零构造 I/O 且写入确认弹窗先于守卫执行；`AuthenticAMD` / `HygonGenuine` 与离线/`--capture` 保持放行）：

| 域 | 守护范围（Core + CLI + GUI） | 消除的 Intel 跨厂商缺陷 | 显式保留豁免 / 离线路径 |
| --- | --- | --- | --- |
| **D06** | Core（[r84_s03_amd_oc.cpp](../gui/core/r84_s03_amd_oc.cpp) `lockAmdTscAllThreads`/`R8LiveAmdSmuTransport` 5 方法/`readStrixHaloPmTable`/`applyPerfBiasPreset`/`{read,apply}FchBclk`/`applyAmdPState`/`applySmuioField`/`{read,write}PercoreCppc`、[r8_amd_gaps.cpp](../gui/core/r8_amd_gaps.cpp) `R8Tr5MbFallbackController` 3 方法）、CLI 全部 10 条实时路径（含 `cpufunctions` 20 项实时操作与 `tr5-fallback`）、GUI 全部 32 项实时槽；同步修复非 AMD `detect`/`bycore` 错报 `ccx_count: 7 -> 0`（GUI `detectCcxCountSpin_` 下限扩至 `0`） | 消除 `percore-cppc`/`clkstretch`/`amdvf` 在 Intel 返回 `-5 (-EIO)` 及 26 核 Xeon `ccx_count: 7` 伪拓扑 | `detect`（含 `--action`）、`granite-audit`、`flushCpuFuncX3dCache`、全部 `--capture` 与离线子命令 |
| **D01** | CLI（[cli/r9_d01_cmd.cpp](../cli/r9_d01_cmd.cpp)）& GUI（[gui/r9_d01_live_panels_widget.cpp](../gui/r9_d01_live_panels_widget.cpp)）：`r9-gpt-mb` 全部 5 项实时操作、`r9-am5-tuners` `refresh`/`apply`、`r9-tr5-vrm0` & `r9-tr5-vrm1` `init`/`refresh`/`apply-rail`、`r9-dram-rgb --bus amd\|amd-fch-smb`（GUI `idx == 1`） | 消除 `gpt-mb probe` 在 Intel 上盲探 Strix Halo 硬件及误触 AMD EC/FCH | Intel `dram-rgb`、`meta`、全部离线/`--capture` |
| **D04** | CLI（[cli/r9_d04_cmd.cpp](../cli/r9_d04_cmd.cpp)）& GUI（[gui/r9_d04_board_vrm_widget.cpp](../gui/r9_d04_board_vrm_widget.cpp)）：`vrmread-am5`、`vrmzenith`、`dyn-edc` 及显式 `--strix-halo` | 消除 `vrmzenith` `-5` 与 `dyn-edc` 在 W790 静默返回 `rc=0` 全零 | Intel/通用 `vrmread`/`vrmread-free`/`vrmread-ecram`/`asusvrm`/`vclamp`/`fan-*` |
| **D05** | Core（[r84_s02b_board_eng.cpp](../gui/core/r84_s02b_board_eng.cpp) `R84SioSbRmiTransport` 全部 7 方法）、CLI `handleSbRmi`（[cli/r9_d05_cmd.cpp](../cli/r9_d05_cmd.cpp)）、GUI 7 项 `onSbRmi*` 槽（[gui/r9_d05_board_eng_widget.cpp](../gui/r9_d05_board_eng_widget.cpp)） | 消除 `sbrmi` 在 Intel 主机盲访问 SIO 报 `-5 (-EIO)` | `decode`/`presets`/`--capture` 及非 AMD 通道 |

---

### 2.6 [P1] Intel 实时遥测修复（D08 `pm0` RAPL、D09 `oc-gate`/`vf-read`、D11 `pf-monitor --live-msr`）

- **D08 `r9-intel-xoc-pm pm0` RAPL 实时封装功耗（[gui/core/r84_s04b_xoc_pm_tools.h](../gui/core/r84_s04b_xoc_pm_tools.h)、[gui/core/r84_s04b_xoc_pm_tools.cpp](../gui/core/r84_s04b_xoc_pm_tools.cpp)、[cli/r9_d08_cmd.cpp](../cli/r9_d08_cmd.cpp)、[gui/r9_d08_xoc_pm_widget.cpp](../gui/r9_d08_xoc_pm_widget.cpp)）**：
  - **三重根因与实机验证**：CLI `runPm0` 未在 tick 间延时（`MSR 0x611` 约 1 ms 更新，连续背靠背读得 `delta == 0`）；Core `IntelPm0Monitor::tick()` 硬编码按 `1.0 s` 结算未计真实 `dtSec`；且 CLI 未读 `MSR 0x606`，GUI `pm0EnergyUnitSpin_` 默认值 **`0.0625`**（`2^-4 J`）更是偏大 **1024×**。实机只读验证 `MSR 0x606 = 0x000a0e03`（`ESU = 14`, `2^-14 = 61.035 uJ/LSB`），`MSR 0x611` 经 `271.773 ms` 增长 `2,114,036` -> **`474.77 W`** 实时封装功耗（与 `553 W` VRM VCCIN 对应 ~86% FIVR 效率；`MSR 0x639` 在 Xeon SPR-WS 恒为 0，故坚持使用通用 `MSR 0x611`）。
  - **修复**：Core `init()` 读取 `MSR 0x606`（mock 未播种 `0` 安全回退 `1/16384`）并记录 `bus.clock().nowUs()`，`tick()` 执行 32 位回绕安全差分 `(delta * effUnit) / dtSec`（静态 mock 时钟保留 `dtSec = 1.0`）；CLI 新增 `--interval-ms`（`0..5000`，默认 **`200`**，在 `tick()` 前延时确保默认单次调用即产出真实封装功耗）并增发 `sample_interval_ms`/`measured_dt_ms`/`energy_unit_joules`/`energy_unit_source`/`rapl_esu`/`energy_delta_raw`；GUI 修正 `pm0EnergyUnitSpin_` 为 8 位小数默认 **`0.00006104`**、`onPm0Init()` 自动回填 `MSR 0x606` 与 `ESU` 摘要、`onPm0TogglePoll(true)` 自动初始化（零构造 I/O）。
- **D09 `r9-octvb-vf oc-gate` & `vf-read` SPR-WS（`06_8F`）适配（[gui/core/r84_s05_octvb_vf.h](../gui/core/r84_s05_octvb_vf.h)、[gui/core/r84_s05_octvb_vf.cpp](../gui/core/r84_s05_octvb_vf.cpp)、[cli/r9_d09_cmd.cpp](../cli/r9_d09_cmd.cpp)、[gui/r9_d09_octvb_vf_widget.cpp](../gui/r9_d09_octvb_vf_widget.cpp)）**：
  - **根因**：`oc-gate` 默认 `gen=nvl` 并盲读客户端桥 `00:00.0+0xE8`（在 W790 `8086:09a2` 为 `0`），在 4.8 GHz 超频 Xeon 上误报 `"OC Dis!"`；实机 `MSR 0x194 = 0x0e0000`（`OC_LOCK=0, OC_BINS=7`）且 `OCMB 0x80000001 = 0x000007a0`（bit 8/9/10 全开）。同时实机证实 SPR-WS 不支持客户端逐点 VF（`OCMB 0x80010010 -> cc=0x05 OC_NOT_SUPPORTED`），而 `OCMB 0x10 (param2=0)` 域目标正常可读（Domain 0 **`48x @ 1148 mV`**、Domain 2 **`32x @ 1154 mV`**）。
  - **修复**：在 `S05IntelGen` 尾部追加 `SprHedt`（索引 4 不移位），新增先查 CPUID leaf 1（0 次 PCI 读，守住既有 `intelHw.pciOpCount == 1` 单测）的 `s05DetectIntelHost()`；新增 `s05ReadOcGateAuto()` 在 SPR-WS/EMR/GNR 上免读 `00:00.0+0xE8` 改走 **`OCMB 0x80000001`**（失败回退 `MSR 0x194` `oc_bins > 0`），CLI/GUI 自动识别 `gen: "spr"` 并增发 `oc_enable_source`/`oc_bins`/`ocmb_caps`/`capid0b_valid`；为 `s05ReadVfPoints` 增加可选 `VfPointsReadDiag *diag`，当遇到 `0x05`/`0x1f` 空点时附加 1 次只读 `OCMB 0x10 (param2=0)` 域目标探测并在 CLI 与 GUI 诚实返回 **`-ENOTSUP`** + `vf_points_supported: false` + `domain_target`（`48x @ 1148 mV`）。
- **D11 `r9-ui-util pf-monitor --live-msr` 移除假占位 VRM + 可选 `--probe-vrm`（[gui/core/r84_s07_ui_util.h](../gui/core/r84_s07_ui_util.h)、[gui/core/r84_s07_ui_util.cpp](../gui/core/r84_s07_ui_util.cpp)、[cli/r9_d11_cmd.cpp](../cli/r9_d11_cmd.cpp)、[gui/r9_d11_ui_util_widget.h](../gui/r9_d11_ui_util_widget.h)、[gui/r9_d11_ui_util_widget.cpp](../gui/r9_d11_ui_util_widget.cpp)）**：
  - **根因**：此前 `--live-msr` 在读取真实 CPU 频率/温度的同时，静默混入硬编码假占位 VRM 常量（CLI `vrm_code: 2 / 1250 mV / 150 W / 50 °C`、GUI `1250 / 145 / 54`）。
  - **修复**：Core 新增 `R84PfVrmReading::vrmAvailable`/`vrmSource`、`createMode1CpuOnly()` 与只读 `probePfLiveVrm()`（支持 `R8Vrm2206`/`R8Vrm3701`/`R8Vrm2825` 与多态 `R8Vrm152c`/`R8Vrm1528`）；CLI 新增 opt-in `--probe-vrm`（与 `--capture` 互斥 `rc=2`）并落地 4 分支精确行为（裸 `--live-msr` 输出 `vrm_available: false, vrm_source: "unavailable", vrm_code: 0, 0/0/0` 且 0 EC I/O；仅传 `--vrm-code` 保留 `driver_tag` 且清零未提供数值；显式读数走 `cli_override`；`--probe-vrm` 输出 `live_vrm` 或优雅降级 `probe_unavailable`）；GUI 新增 `Manual VRM Input`（live 默认关）与 `Probe Live VRM`（默认关、零构造 I/O），未探测时 V/P/T 单元格显示 `"N/A (VRM unprobed)"` 并保留既有 `vrmCodeSpin == 0 -> -ENODEV` 校验。

---

### 2.7 [P1/P2] 硬件协议、传感器、SPR BIOSMB、Linux RAS/EDAC 与遗留 `06_8F` 只读解锁

- **D05 `peci` 忙位轮询与协议校验（解锁 W790 实机 `58.3 °C` 与 SPR PECI Rev 4.1 DIB）（[gui/core/r84_s02b_board_eng.h](../gui/core/r84_s02b_board_eng.h)、[gui/core/r84_s02b_board_eng.cpp](../gui/core/r84_s02b_board_eng.cpp)、[cli/r9_d05_cmd.cpp](../cli/r9_d05_cmd.cpp)、[gui/r9_d05_board_eng_widget.cpp](../gui/r9_d05_board_eng_widget.cpp)）**：
  - 实机 SIO Bank 7 纯读证实 W790 PECI 实际在线：`B7[0x01]=0x84`（GO bit 1 自清）、`B7[0x09]=0x64`（100 °C TjMax）、`B7[0x25]=0x00`（无 FCS 错）、`B7[0x2B..2C]=0x00, 0x41`（**SPR PECI Rev 4.1 DIB**）、`B7[0x31..32]=0x92, 0xF5`（`-41.72 °C` -> **`58.3 °C`**，吻合 `coretemp 59.0 °C`）。原实现触发 `0x01=0x86` 后零延时零忙位轮询直接读出陈旧 `0x0000` -> 误报 `temp_c: 100` 且放行 `CC=0x00` / 全零 DIB。
  - **修复**：新增 `waitManualCmdComplete(preCtrl)`（强制 5 ms 延时 + 仅当 `(preCtrl & 0x82) == 0x80` 时轮询 `B7[0x01] & 0x02 == 0` 最多 60×5 ms，避免普通 map mock 挂死）、`completionCodeToErrno()`（`0x40 -> 0`, `0x00 -> -ENODEV`, `0x80/0x81 -> -ETIMEDOUT`, `0x82 -> -EAGAIN`, `0x90 -> -EINVAL`, `0x91/other -> -EIO`）与 `hasFcsError(raw & 0x1F)`；`getTempC()` 拦截 FCS 错、`tjMax == 0`、`0x0000`/`0xFFFF`（`-ENODEV`）与 `0x8000..0x8003`（`-EIO`）并按 10.6 定点就近取整；`getDib`/`customRead`/`customWrite` 在 `SafeHardwareWrite` 下严校 FCS/全零 DIB/非 `0x40` CC；CLI & GUI 失败时保留诊断字段且绝不显示 `PECI Temp = 0 C`。
- **D05 `fivr` Bank-3 `0xFFFF` 前置检查（零 `EC[1, 0x37]` 副作用写入）（[gui/core/r84_s02b_board_eng.cpp](../gui/core/r84_s02b_board_eng.cpp)、D05 CLI & GUI）**：
  - 实机 Bank 3 13 路 ADC 全为 `0xFFFF`（未装配浮空误算 `3196.875 mV`），且原 `refresh()` 先写 `EC[1, 0x37] = 0..4` 造成只读命令副作用篡改 `EC[1, 0x37] == 0x04`。现重排 `refresh()` 先只读检查全部 13 路 Bank-3 ADC 并对 `applyDomainTarget()` 做前置检查：全 `0xFFFF` 立即 `-ENODEV` 且 **0 次写入 `EC[1, 0x37]`**（保持全 `0x00` 既有 mock 兼容）。
- **D01 Force Sensor & Mount Compass 两层守卫（[gui/core/r8_new_panels.h](../gui/core/r8_new_panels.h)、[gui/core/r8_new_panels.cpp](../gui/core/r8_new_panels.cpp)、[gui/core/r8_unported_panels.cpp](../gui/core/r8_unported_panels.cpp)、[cli/r9_d01_cmd.cpp](../cli/r9_d01_cmd.cpp)、[gui/r9_d01_live_panels_widget.cpp](../gui/r9_d01_live_panels_widget.cpp)）**：
  - **Layer 1（Core `0xFFFF`/`0xFF` 未装配哨兵）**：`r8OldForceReadSnapshot`（`SafeHardwareWrite`）、`R8ForceSensorCompatController::poll` 与 `R8NvlPressureEngine::pollOnce`（导出 `r8NvlPressureIsUnpopulatedSentinel`）对 Bank-3 全 `0xFFFF` / Bank-2 全 `0xFF` 返回 `-ENODEV`（保留 `FaithfulElfReplay`、`r8ForceSensorLegacyConvert(65535)` 与值 `120` 不动）。
  - **Layer 2（D01 CLI & GUI `dmiBoardName` 门禁）**：在 `mount-compass` 与 `force-sensor`（`poll`/`led-get`/`led-set`）校验 `!dmiBoardName.empty() && !r8ForceSensorMenuVisible(edition, dmiBoardName)`，在非 `"EDITION 20"` / `"Z990 APEX|EXTREME"` 主板（如 `"Pro WS W790-ACE"`）直接 `-ENODEV` 且 **0 EC I/O**（消除 W790 Bank-2 全 `0x00` 假成功）。
- **D03 `r9-rw-debug biosmb-read/write --spr`（SPR PCU CR1 `8086:3259` `0x8C`/`0x90`）（[gui/core/r84_s01_rw_debug.h](../gui/core/r84_s01_rw_debug.h)、[gui/core/r84_s01_rw_debug.cpp](../gui/core/r84_s01_rw_debug.cpp)、[cli/r9_d03_cmd.cpp](../cli/r9_d03_cmd.cpp)、[gui/r9_d03_rw_debug_widget.cpp](../gui/r9_d03_rw_debug_widget.cpp)）**：
  - 实机证实 `ff:1e.1`（`8086:3259`）PCI 配置空间为 `256 B`（故 `--gnr` 访问 `0x194` 报 `-22`），而 `0x8C`（`BIOS_MAILBOX_DATA`）/`0x90`（`BIOS_MAILBOX_INTERFACE`）均可干净访问。Core 新增 `R84BiosMbTransport::SprPcuCr1Pci`、静态 `discoverSprPcuCr1()`（先经 `pciSysfs` 扫 `8086:3259`，再扫全 PCI 总线 `(bus, 30, 1)`，无硬编码 bus `255`）、重构共享 `transactPciMailbox()`（SPR 始终走干净 `RUN_BUSY` 轮询，不沾染 GNR 回放 bool 反转，全 3 传输保留 `r8RequireIntelCpu`）及离线 `"is_spr": true` 解码；CLI 新增 `--spr`（互斥 `--gnr` `rc=2`）与自动 B:D:F 发现；GUI 新增 `"SPR PCU CR1 PCI (0x90 / 0x8C)"`（零构造 I/O）。
- **D02 `r9-whea-monitor` Linux EDAC sysfs + 有界非阻塞 `/dev/kmsg` APEI/GHES/EDAC RAS 解析器（[gui/platform/linux_r9_devices.h](../gui/platform/linux_r9_devices.h)、[gui/platform/linux_r9_devices.cpp](../gui/platform/linux_r9_devices.cpp)、[gui/core/r8_unported_panels.h](../gui/core/r8_unported_panels.h)、[gui/core/r8_unported_panels.cpp](../gui/core/r8_unported_panels.cpp)、[cli/r9_d02_cmd.cpp](../cli/r9_d02_cmd.cpp)、[gui/r9_d02_os_panels_widget.h](../gui/r9_d02_os_panels_widget.h)、[gui/r9_d02_os_panels_widget.cpp](../gui/r9_d02_os_panels_widget.cpp)）**：
  - **实机根因**：EL8 `skx_edac` 在 ACPI APEI Firmware-First 下收到 `COR_ERR_CNT = 0`（`Bank 255: 0x940000000000009f`），打印 `EDAC MC0: 0 CE memory read error on CPU_SrcID#0_MC#0_Chan#0_DIMM#0` 却向 sysfs `ce_count` 加 `0`，导致 `/sys/devices/system/edac/mc/mc0..3` 全 `0` 而 `/dev/kmsg` 实际积压 **10,355** 条记录（含 **2,746** 条 `[Hardware Error]`、**43** 组 `APEI Generic Hardware Error Source`、`NODE 0 CPU0_DIMM_A1` 与 ~**1,084** 条 `EDAC MC0: 0 CE` 事件）。
  - **修复**：升级 `LinuxSysfsWheaSource`（零构造 I/O、支持可注入 `sysRoot`/`kmsgPath`）同步采集 EDAC sysfs（`mc*`/`dimm*`/`rank*`/`csrow*`）与非阻塞 `/dev/kmsg`（`O_RDONLY | O_NONBLOCK | O_CLOEXEC`、`fstat()` 仅放行 `S_ISCHR`/`S_ISREG` 拒绝 FIFO `-EINVAL`、`EPIPE` 环覆盖有界重试 `<= 8`、硬上限 `65,536` 条 / `8 MiB`，无权限时优雅退回 sysfs）；Core 新增 `R8LinuxRasSummary`、可选虚函数 `fetchLinuxRasSummary()` 与便携解析器 `r8ParseLinuxKmsgLine`/`r8FinalizeLinuxRasSummary`（`max(1, K)` 捕获 EL8 `0 CE`、跳过 6 类 `EDAC skx` 附行防倍增、关联 `{N}[Hardware Error]` 块、以 `max(...)` 去重防多算、最多留存 32 条最新事件）；CLI 增发 `"linux_ras"` 并更新 `total_recent_boot_errors`，GUI 状态横幅展示实时 CE/UE/MCE/MC 与受影响 DIMM 标签。
- **遗留 Intel CLI `06_8F`（SPR-WS）只读解锁（3 条命令）（[gui/core/intel_oc.h](../gui/core/intel_oc.h)、[gui/core/intel_oc.cpp](../gui/core/intel_oc.cpp)、[gui/core/intel_turbo.h](../gui/core/intel_turbo.h)、[gui/core/intel_turbo.cpp](../gui/core/intel_turbo.cpp)、[gui/core/intel_energy.h](../gui/core/intel_energy.h)、[gui/core/intel_energy.cpp](../gui/core/intel_energy.cpp)、[cli/commands.cpp](../cli/commands.cpp)）**：
  - 实机逐条核验 12 条 `06_B7` 门控命令，仅解锁硬件位域 100% 兼容的 3 条只读命令：`intel-oc-read`（`OCMB 0x10` Core 48x/1148 mV, Ring 32x/1154 mV）、`intel-turbo-read`（`-p` `0x1AD=0x30`/`0x1AE=0xff`, `-e` 仍按非混合核返回 `-ENOTSUP`）与 `intel-energy-read`（`MSR 0x1FC`）；其余位域不兼容或硬件拒绝的命令（`intel-limits-read` `0x64F` bit 18 越界、`intel-avx-read` `0x1A` 布局差异、`intel-bclk-voltage`/`vf`/`iccmax`/`tvb`/`memory`/`clock`）全部严格保持门控。
  - 采用增补方式提供 `hasIntel*ReadProfile()` / `readIntel*ReadOnly()`（仅接受 `06_B7 || 06_8F` 且裸机校验不变），仅在 `cli/commands.cpp` 三条 `*-read` 分支接入并在 `06_8F` 强制输出 `editable: false`；既有 `hasIntel*Profile()` / `readIntel*()` / 全部 `*-set` 写路径（严格 `06_B7`，`06_8F` 返回 `-95 -ENOTSUP` 零写入）、legacy Qt 面板、`cli/commands.cpp::parse()` 顶层命令表与 `--emit == 1780` 报告数 100% 不动。

---

## 3. 安全红线与本地 / CI / 实机验证边界

- **未触碰红线**：[port/abi/octool_hwio_abi.h](../port/abi/octool_hwio_abi.h)、[port/hal/octool_hwio.c](../port/hal/octool_hwio.c)、[port/hal/octool_hwio.h](../port/hal/octool_hwio.h) 及内核模块 [port/kmod/octool_hwio.c](../port/kmod/octool_hwio.c) **100% 零改动**；`cli/commands.cpp::parse()` 顶层命令表与 `--emit == 1780` 报告数不变；H01 `FlashEC` `-EPERM`、遗留 `06_8F` 全部写路径 `-ENOTSUP` 与 Granite `0x00625700` 写保护维持不变；全部 GUI 控件坚守零构造硬件 I/O 不变量。
- **本地已验证（R16 Wave 1 全部领域切片）**：
  - **静态 Clang（`-std=c++11 -O2 -Wall -Wextra -Werror -UNDEBUG -static`）**：`r8_bus_vrm_core_test`（12 组）、`r84_s02a_core_test`（10 套件）、`r84_s01_core_test`（10 组）、`r84_s02b_core_test`（10 组）、`r84_s03_core_test`（11 组）、`r8_amd_gaps_core_test`（8 组）、`r8_route_actions_core_test`（5 组 / 174 断言）、`r8_intel_gaps_core_test`（117/117 + R16）、`r84_s04a_core_test`（10 组）、`r84_s04b_core_test`（14 组）、`r84_s05_core_test`（9 组）、`r84_s06_core_test`（8 组 / 773 断言）、`r84_s07_core_test`（11 组 / 773 断言）、`r8_new_panels_core_test`（4 组）、`r8_unported_panels_core_test`（9 组）、`r9_foundation_core_test`（27 项对齐目录）、`r10_parser_fuzz_a_test`（7,744 向量）、以及 `r9_d01`–`r9_d11` 全部受影响 CLI 单测（含 D05 200 次调用与 D10 1,056 项检查）100% PASS；遗留 `06_8F` 只读切片（`intel_{oc,turbo,energy}_core_test`、`cli_test --emit == 1780`、`test_intel_oc_core.py`）由 Wave 1B 独立校验闭环。
  - **专项树外变异验证**：跨 D01–D11 11 个领域切片累计 **105/105 项变异全击杀**（D01 7/7、D02 6/6、D03 8/8、Bus/VRM/D04 14/14、D05 10/10、D06 10/10、D07/Route 12/12、D08 10/10、D09 8/8、D10 15/15、D11 5/5；逐项破坏新增守卫/解包/探测/安全修复 -> 对应单测必败 -> 完好树 100% 复绿），另加 Wave 1B 遗留 `06_8F` 切片变异验证。
  - **多目标交叉编译（`zig c++ -Wall -Wextra -Werror -Wsign-compare -Wreorder -Wimplicit-fallthrough -Woverloaded-virtual`）**：全部受影响核心/CLI/GUI/测试编译单元通过 Linux `x86_64-linux-gnu.2.28`（对接真实 EL8 Qt 5.12 头文件 `-DQT_DISABLE_DEPRECATED_BEFORE=0x050C00`）与 macOS `aarch64-macos` 严格交叉编译（D06 13/13 与 D10 15/15 Qt5 行为桩运行测试全部 PASS）。
  - **仓库策略与文档门禁**：`port/ci/validate-local.py`（ABI/HAL SHA-256 锁定、全量 `docs/` 相对链接校验与确定性源码包校验）与文档纯 LF / 无 BOM / 脱敏检查均通过。
- **未运行，等 CI**：
  - Linux 原生 Qt5 无头 GUI 回归运行（`gui/tests/regression.cpp` 与 `r9_d01..d13_gui_test`）及 POSIX `mkfifo` 运行时测试 — **未运行，等 CI**。
  - Linux 原生 `cli/test_process.py` / `cli/test_r7_platforms.py`、ASan/UBSan + `cppcheck` 静态/模糊测试、以及 11 发行版 RPM/DEB 打包与 Kbuild/QEMU 矩阵 — **未运行，等 CI**。
  - `v2.0.1-r16` 物理 Intel Xeon w7-2595X + Pro WS W790-ACE（以及物理 AMD 9950X3D2 + ProArt X870E 交叉回归）实机复测（复验 BAR4 `0x0780` 自动发现、`checkVrm()` `0x0f` + `R8Vrm152c`/`R8Vrm1528` 4 轨实测、`vrmread-ecram` 双 8-bit 解包、`w790-refresh` 跳过缺失 `0xc4`、`launch-audit --live` `intel_ctl2` 26 核、`pm0` 实时 ~`475 W` RAPL、`oc-gate` `OCMB 0x01` + `vf-read` `-ENOTSUP`/`48x @ 1148 mV`、`peci` 实机 `58.3 °C` & Rev 4.1 DIB、`fivr`/`force-sensor`/`mount-compass`/`dimm-flex`/`z790-*` 与跨厂商 AMD 守卫 `-ENODEV`、`biosmb-read --spr`、`r9-whea-monitor` EL8 `skx_edac` `0 CE` + APEI 捕获、`memtime` SPR IMC 拓扑与遗留 `06_8F` 三条只读解锁）— **未运行，等 CI**。

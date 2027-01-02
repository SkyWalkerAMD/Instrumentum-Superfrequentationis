# CHANGELOG

<!-- r16-live-w790-spr-ws-fixes-2027-01-02 -->
## 未发布 — 2027-01-02（R16 物理机 Xeon w7-2595X + Pro WS W790-ACE 253 命令只读验收与 12 切片全链路修复：PCH SMBus BAR4、Infineon XDPE152x VRM、RCD 安全修复、SPR-WS IMC/路由/守卫与实时遥测闭环）

- **基于 `v2.0.1-r15`（`50/50` CI 全绿 + 物理 9950X3D2 8/8 复测通过）首次在物理 Intel Xeon w7-2595X（Sapphire Rapids-WS Refresh `06_8F` Stepping 8，26C/26T，26 核满载 `4800 MHz` / `553 W` VCore）+ ASUSTeK Pro WS W790-ACE（BIOS `2003`，64 GB Hynix DDR5-6400 RDIMM ECC，Rocky Linux 8.10 `4.18.0-553.el8_10`）完成 253 命令严格只读全量验收与桌面 GUI 冒烟（`dmesg` Δ = `0`，`10355 -> 10355`；`ldd` `68/68` 库零缺失、`--diagnose` `rc=0`、离屏 `0` 崩溃），并针对实机暴露的 P0/P1/P2 根因完成 12 个并行切片全链路修复**（详见 [docs/r16-live-w790-spr-ws-fixes.md](docs/r16-live-w790-spr-ws-fixes.md)）：
  - **[P0] PCH SMBus 动态 BAR4/BAR0 发现（`ensureMbSmb`，跨 D01/D04/D05/D06/D08/D10）**：`gui/core/r8_bus_vrm.cpp` `R8MbSmbTransport::discover()` 补齐通用 Intel PCI `00:1f.4`（严格要求 class `0x0C05`）动态 BAR4 I/O（W790 `8086:7aa3` 自动发现 **`0x0780`**，消除硬编码 `0xefa0` `-16 -EBUSY`）及 64 位 BAR0 MMIO 发现；在 `gui/core/r9_live_transport.{h,cpp}` 新增构造期零 I/O 的惰性 `ensureMbSmb()` 并接入 6 域 CLI + GUI 实时路径（显式 `--io-base`/`--smbus-*` 覆盖优先）。
  - **[P0] `checkVrm()` `0x0f` 错位修复、Infineon `R8Vrm152c`/`R8Vrm1528` 与 W790 EC Bank 4 双 8-bit 回绕解包（`D04`）**：修复 `checkVrm()` 改用 EC-SMBus opcode `0x0b` 2 字节块读识别 `[0x03, 0x8c]` -> `vrmCode 0x0f`；新增 `R8Vrm152c`（`0x05f0`, `0xbe`, XDPE152C4）与 `R8Vrm1528`（`0x05f8`, `0xbc`, XDPE15284）全 16 位 Linear16（`exp=-9`）+ Linear11 遥测（吻合实机 `2136.72 mV / 258.5 A / 553 W / 51 °C / Vin 12.09 V / Iin 47.75 A / Pin 571 W`）及 `asusvrm` 控制方法；`vrmread-free` 探测 `0x0f` 自动配置 4 轨 W790 布局并干净跳过缺失 `0xc4`；新增只读 `detectW790Vrm152cForEcram` 与 `W790EcramWrapHint` 精确恢复 `vrmread-ecram` 双 8-bit 回绕（`4 -> 260 A`、`42 -> 554 W`，消除 `2.000 V` 数学混叠，`FaithfulElfReplay` 保留原始 BE16）。
  - **[P0] DDR5 RCD VRM 硬件安全修复、SPR-WS IMC 拓扑、`dimm-flex` 双层守卫与 I3C 诊断（`D10`）**：`discoverDdr5RcdAddresses()` 在 `SafeHardwareWrite` 下改用只读 `probeAddress()`（0 次 SMBus 写入，根治向在位 W790 CPU VRM `0xBC`/`0xBE` 误写 `0x80=0x00` 隐患），且 CLI/GUI 拒绝 `rcd-*` 走 `ec-smbus`（`-ENODEV`, 0 操作）；新增只读 `readSprImcTopology()`（`fe:00.1` `8086:3251` -> `MEM0..3_BAR` `DIMMMTR`/`MCMTR`，报告实机 1R/2R 与 ECC 且绝不臆造 NDA 时序）并接入 `--platform auto|spr`；`dimm-flex` 叠加 `r9RequireIntelLiveGen` + PCI `00:00.0` `0x09A0..0x09B0` 双层守卫消除 W790 伪 `147 °C`；RDIMM 扫描 0 设备时输出 CPU 内部 I3C BIOS SAI 锁定诊断。
  - **[P0] `detectGnrSpR8()` `06_8F` 修复、D07/D08/D04 Intel 世代守卫与 `w790-refresh` 可选 `0xc4`**：为 `detectGnrSpR8()` 增补可选 `cpuidLeaf1Eax` 修复 Xeon w7-2595X 被误判为 GNR-SP（`intel_ctl5` -> `intel_ctl2`, `core_count: 26`）；在 `r8_hw_transport.h`/`r9_live_transport.h` 新增 `r8RequireIntelGen` / `r9RequireIntelLiveGen`，阻止 `z790-timings-adl`/`z790-adl-report` 在 W790 `0x09a2` 读未映射 `0xfed10000` 伪造 `rc=0`，并使非匹配 Intel 世代命令（`nvl-status`、`gnr-vidtable --live`、`perfbias --family gnr-sp`、`{adl,arl,gnr,nvl}-xoc`、`{adl,arl,nvl}-mb`）统一干净返回 `-19 (-ENODEV)`；`w790-refresh` 优雅跳过缺失 `0xc4`（`MC_VCCD` `"N/A"`, 其余 15 项正常发布）。
  - **[P1] 对称 AMD 专属实时 `-ENODEV` 守卫（`r8RequireAmdCpu` / `r9RequireAmdLiveHost`，跨 D06/D01/D04/D05）**：镜像 R15 Intel 守卫拦截非 AMD 主机对 `r9-amd-oc`（Core/CLI/GUI 全实时入口，同步修复 Intel `detect` 误报 `ccx_count: 7 -> 0`）、`r9-gpt-mb`、`r9-am5-tuners`、`r9-tr5-vrm0/1`、`r9-dram-rgb --bus amd`、`vrmread-am5`、`vrmzenith`、`dyn-edc`、`--strix-halo` 与 `sbrmi` 的实时硬件访问（`-ENODEV`, 0 操作，放行 `HygonGenuine` 与全部离线路径）。
  - **[P1] Intel 实时遥测修复（D08 `pm0`、D09 `oc-gate`/`vf-read`、D11 `pf-monitor --live-msr`）**：`pm0` 接入 `MSR 0x606`（`ESU=14`, `61.035 uJ/LSB`）+ 真实 `dtSec` + CLI `--interval-ms 200`（恢复实机 `~475 W` 封装功耗并修正 GUI `0.0625` 1024× 错偏为 `0.00006104`）；`oc-gate` 新增 `S05IntelGen::SprHedt` 走 `OCMB 0x80000001`/`MSR 0x194` 消除 `"OC Dis!"` 误报，`vf-read` 对不支持逐点 VF 诚实返回 `-ENOTSUP` 并附带 `domain_target`（`48x @ 1148 mV`）；`pf-monitor --live-msr` 彻底移除硬编码假占位 VRM（`1250 mV / 150 W / 50 °C`）并新增可选 `--probe-vrm` 与 GUI 复选框。
  - **[P1/P2] 协议、传感器、SPR BIOSMB、Linux RAS/EDAC 与遗留 `06_8F` 只读解锁**：D05 `peci` 补齐忙位轮询与 `CC`/`FCS`/`0x0000` 校验（解锁实机 `58.3 °C` & SPR PECI Rev 4.1 DIB）；`fivr` 前置 Bank-3 `0xFFFF` 检查消除只读命令篡改 `EC[1, 0x37]`；D01 Force Sensor / Mount Compass 补齐 `0xFFFF`/`0xFF` 哨兵与 `dmiBoardName` 双层拦截；D03 新增 `biosmb-read/write --spr`（PCU CR1 `8086:3259` `0x8C`/`0x90` 自动发现）；D02 `r9-whea-monitor` 新增 EDAC sysfs + 有界非阻塞 `/dev/kmsg` APEI/GHES/EDAC 解析器（捕获 EL8 `skx_edac` `0 CE` 纠错事件）；遗留 `intel-oc-read`、`intel-turbo-read`、`intel-energy-read` 增补 `06_8F` 只读解锁（`editable: false`，全部写路径严格锁定 `06_B7`）。
  - **本地与 CI 验证边界**：`port/abi/*`、`port/hal/*`、`port/kmod/*` 及 `cli/commands.cpp::parse()` 顶层命令表（`--emit == 1780`）100% 未动；本地静态 Clang 全部受影响核心/CLI 套件、跨 11 领域切片 105/105 专项变异验证（另含 Wave 1B 遗留 `06_8F` 切片校验）、Linux `x86_64`（对接 EL8 Qt 5.12 头文件）与 macOS `aarch64` `zig c++` 严格交叉编译及 `port/ci/validate-local.py` 均通过；Linux 原生 Qt5 GUI 实跑、`cli/test_process.py` / `cli/test_r7_platforms.py`、ASan/UBSan + `cppcheck`、11 发行版打包与 Kbuild/QEMU 矩阵及 `v2.0.1-r16` 实机复测均为**未运行，等 CI**。
<!-- /r16-live-w790-spr-ws-fixes-2027-01-02 -->

<!-- r15-live-9950x3d2-vrm-guards-parity-2027-01-02 -->
## 未发布 — 2027-01-02（R15 满载 9950X3D2 88 命令验收、ASP2206 / EC Bank 4 VRM 修复、全域 Intel 实时安全守卫、R11–R14 GUI↔CLI 1:1 收口与 Granite 实机标定 PM 视图）

- **基于 `v2.0.1-r14` 在物理 AMD Ryzen 9 9950X3D2（Granite Ridge 双 3D V-Cache `1Ah/44h`，`192 MiB L3`）+ ASUS ProArt X870E-CREATOR WIFI（BIOS `2604`，Rocky Linux 8.10 `4.18.0-553.el8_10`）16 核 `stress` 满载（~`242 W` PPT）下完成 88 命令纯只读实机验收及 13 域全量扫描（`dmesg` Δ = `0`，`1334 -> 1334`，0 崩溃 / 0 P0），并落地 7 条根因实证与全链路修复**（详见 [docs/r15-live-9950x3d2-vrm-guards-parity.md](docs/r15-live-9950x3d2-vrm-guards-parity.md) 与 [docs/amd-granite-pm.md](docs/amd-granite-pm.md) R15 附录）：
  - **`v2.0.1-r14` 满载实机验收（88/88 PASS）**：验证 EL8 三件套 RPM（0 缺失库、0 DKMS `CLEAN` 告警、Polkit、`--diagnose` `rc=0`、22 张离屏 PNG）、`amd-pstates` Zen 5 `1Ah/44h` SVI3（`1270`/`850 mV`）、`amd-smu-read --profile granite-ridge --message 1|2|5` 与负向写门禁、`0x00620205` 242 W 稳态 PM 功耗块 `0.01 W` 吻合及全部 13 域只读路径；`writePercoreCppc` 实机写测试按非空闲安全门禁跳过。
  - **ASP2206（MPS `MP2857`，`0x99=0x02`, `0x9a=0x2857`）输入遥测修复与 `setLoopOrPage(>1)` 守卫（`D04`）**：3 轮只读实机探测实证 ProArt X870E 未接外部 `IINSEN`（`0x89/0x97` 仅噪声底 `0.125 A / 2 W`），真实估算输入遥测位于 Page 0 `0x8e`（`MFR_READ_IIN_EST`, `0xe8a3 -> 20.375 A`）与 `0x93`（`MFR_READ_PIN_EST`, `0x181f -> 248.0 W` vs `228 W` 输出 = `91.9%` 效率）；`gui/core/r8_bus_vrm.{h,cpp}` 在 `SafeHardwareWrite` 下优先按标准 PMBus Linear11 解码 `0x8e`/`0x93` 并仅在 `-ENOTSUP`/`0x0000`/`0xffff` 时回退 `0x89`/`0x97`（`FaithfulElfReplay` `& 0x7ff` 保持不动），同时 `setLoopOrPage(>1)` 返回 `-EINVAL` 防止 4 环路误切配置页。
  - **ProArt X870E EC Bank 4 `vrmread-ecram` 两阶段固件缺陷修复与 `vrmread-free` 自动探测（`D04`）**：逐比特实证 10 组实机快照确认 8051 EC 固件将 ASP2206 `0x96` 按 Linear11 左移 3 位再截断为 8 位（`EC[4,0x1d]=0`, `0x1e=(m<<3)&0xFF`，Rail 0 每 `64 W` / Rail 1 每 `16 W` 回绕）；`gui/core/r84_s02a_board_vrm.{h,cpp}`、CLI 与 GUI 落地基于 `V*(I+0.5)` 消歧与 `1.5 W` 未来 BIOS 守卫的 `±0.00 W` 模解包（`ASP2206-ECRAM-POUT-WRAP`，`FaithfulElfReplay` 保留原始 BE16）；`vrmread-free` 默认 `--vrm-type` 改为 `"auto"` 并接入 `checkVrm()` 自动探测及 `-ENODEV` 未命中守卫（0 盲探 `0x40`）。
  - **`vclamp` / `vclamp-monitor` AMD 自动识别、有界 Linux DMI 读取与跨厂商 `pf-monitor --live-msr`（`D04` & `D11`）**：`vclamp` 与 `vclamp-monitor` 补齐 PCI `0:0:0` 自动 AMD 识别（CLI + GUI，离线 `--capture` 零触碰），并在 `gui/platform/linux_r9_devices.{h,cpp}` 新增有界 `readLinuxDmiBoardName()`（上限 256 B）自动填充 `board_product`；`pf-monitor --live-msr` 升级为跨厂商分派（`gui/core/r84_s07_ui_util.{h,cpp}`），AMD Zen 1–5 走 `MSR 0xC0010293` + 只读 PCI `0:0:0` `0xE0/0xE4` NBIO SMN `0x00059800` Tctl + 共享有界 `readLinuxK10TempC()` 回退，在无 `k10temp` 的 EL8 `4.18` 上直接生效且零触碰 Intel `0x19C`/`0x198`。
  - **全域跨厂商 `GenuineIntel` 实时安全守卫（D01/D03/D04/D05/D07/D08/D09/D10/D11/D12）**：新增共享 `r8RequireIntelCpu`（`gui/core/r8_hw_transport.h`）与 `r9RequireIntelLiveHost`（`gui/core/r9_live_transport.h`），在 10 个域的 Core + CLI + GUI 实时入口拦截非 Intel 主机并返回 `-ENODEV`（0 次硬件访问、GUI 零构造 I/O），根治 **P0 `perfbias` 跨厂商写 AMD `MSR 0x48`（`IA32_SPEC_CTRL`）高危隐患**、`hgs` `-EIO` 与 **`oc-gate` 默认 `nvl` 在 AMD 上静默误报 `rc=0` 假阳性**，同时保留 `arc-oc`、`r9-arc-monitor`、`launch-audit`、D03 原始原语与全部离线路径。
  - **R11–R14 GUI ↔ CLI 1:1 差异全量收口**：修复 D06 P0 `writePercoreCppcLive()` 无选择性 `has*` 复选框导致 `Target MHz` 静默覆盖 `MaxPerf` 缺陷、补齐 GUI 实时多窗口增量 `clkstretch`、修复 CLI + GUI `tr5-fallback` 误走 Intel `0xefa0`（改为 `ensureAmdFchSmb`）并补齐 `Detect` 拓扑/双 X3D 行、离线 `--zen5` 与独立 `Flush X3D Cache`；D10 补齐 CLI + GUI EXPO 1.1 逐档案明细、GUI `pmic-read --addr auto` 多 DIMM 读取、`Memtime` Bank/刷新槽选择器与遗留 `UmcPanel` `0xFFFFFFFF` `"Unmapped (0xffffffff)"` 标签；D04 补齐 `asusvrm` 自动识别与 `checkVrm()`、`--mode safe|replay` 切换与 Fan `Read All 7 Channels`；D05 `nct-sio` 补全 `/14E8` 与 `amd_quirk` 结果行；更新 `gui/main.cpp` 过时简介并补充 Zen 5 `1Ah/44h` SVI3 GUI 回归。
  - **Granite Ridge `0x00620205` 实机标定 PM 视图（11 字 / `pmView` 索引 17）、Core Row 1 告警与 `amd-pbo` `0x00625700` / `AmdTuningPanel` G1/G2 对齐**：`gui/core/amd_pm.{h,cpp}` 新增 `graniteLiveCalibrated` 并行向量（`W20..W26`、`W277`、`W113..W115`，零改动既有 `fields[0..55]` 与 `41/19/241` 划分，`W27..W38` 与 `W265` 因 16 核满载读值超过 `5.650 GHz` 有意保持未映射）、Core Row 1 增发 `"voltage_model": true, "measured_voltage": false` 及 GUI 状态提示、`AmdPmPanel` 追加索引 17 并动态显示 `SMU 98.87.0`；`amd_pbo` / `cli/commands.cpp` 保留 `supported_firmware_version: "0x00625400"` 并增发 `write_supported_firmware_version` 与 `read_supported_firmware_versions`（`["0x00625400","0x00625700"]`）；`AmdTuningPanel` 开放 Granite 只读 `smuProbe` / `smuRead (1|2|5)`（保持 `smuSend` 禁用）并对 6 条写路径在弹窗前实施 `0x00625400` 门控。
  - **本地与 CI 验证边界**：`port/abi/*`、`port/hal/*`、`port/kmod/*` 及 `cli/commands.cpp::parse()` 顶层命令表（`--emit == 1780`）100% 未动；本地静态 Clang 全量受影响核心/CLI 套件、60/60 专项变异验证、Linux x86_64 `zig c++` 严格交叉编译（对接 EL8 Qt 5.12 头文件）、`check-r7-coverage.py --check` 与 `port/ci/validate-local.py` 均通过；Linux 原生 Qt5 GUI 实跑、`cli/test_process.py` / `cli/test_r7_platforms.py`、ASan/UBSan + `cppcheck`、11 发行版打包与 Kbuild/QEMU 矩阵及 `v2.0.1-r15` 实机复测均为**未运行，等 CI**。
<!-- /r15-live-9950x3d2-vrm-guards-parity-2027-01-02 -->

<!-- r14-live-9950x3d2-gui-writes-polish-2027-01-02 -->
## 未发布 — 2027-01-02（R14 物理机 9950X3D2 桌面 GUI 验收、PM 表交叉标定、安全可逆写入验证与 EXPO 1.1 / Zen 5 SVI3 / 只读 Granite SMU / CPPC 掩码修复）

- **基于 `v2.0.1-r13` 在物理 AMD Ryzen 9 9950X3D2（Granite Ridge 双 3D V-Cache `1Ah/44h`，`96 MiB × 2 = 192 MiB L3`）+ ASUS ProArt X870E-CREATOR WIFI（BIOS `2604`，Rocky Linux 8.10 `4.18.0-553.el8_10`）完成桌面 GUI 验收、三状态 PM 表交叉标定与 `W1–W5` 安全可逆写入验证（全程 `dmesg` 增量 = `0`，`1387 -> 1387`），并落地四项收口修复**（详见 [docs/r14-live-9950x3d2-gui-writes-polish.md](docs/r14-live-9950x3d2-gui-writes-polish.md) 与 [docs/amd-granite-pm.md](docs/amd-granite-pm.md) 2027-01-02 附录）：
  - **EL8 桌面 GUI RPM 实机验收（PASS）**：安装 `octool-2.0.1-1.el8.x86_64.rpm`（SHA-256 与 `SHA256SUMS.txt` 双端一致），`ldd /opt/octool/bin/octool-real` `0` 缺失库，Polkit 策略已安装，`/usr/bin/octool --diagnose` 与 `/opt/octool/bin/octool-real --diagnose` 均返回 `0`（`online_cpus: 16`、`module_loaded: true`、`helper_installed: true`）；通过 `QT_QPA_PLATFORM=offscreen` + `OCTOOL_SMOKE_SCREENSHOT` 采集 **22 张实机 PNG 截图**覆盖全部 11 个顶层标签页 + 10 个 Intel 子页 + AMD PM 子页，渲染清晰且启动期零硬件寄存器访问，`dmesg` 增量 = `0`。
  - **Granite Ridge `0x00620205`（2452 B / 613 dwords）三状态 PM 表交叉标定（PASS）**：在固定 `5500 MHz` / SMT 关 / DDR5-6400 状态下执行 `Idle` / `1C (CPU 0)` / `4C (CPUs 0,1,8,9)` 同步采集并与 `ASP2206`、`nct-sio`、`MSR 0xC0010293` 及 `amd-pbo-fmax-read` 交叉印证——实证 `W20..W26` 功耗块（`W20/21/22` 与 `SVI ch0..2` 逐比特一致，`W26` Socket PPT `80.45 -> 90.84 -> 100.31 W`，`W277` 平滑 PPT）、`W113..W115`/`W125..W127`（FCLK `2100` / UCLK `1600` / MCLK `3200 MHz`）、`W27..W38`（`5.650 GHz` Fmax）与 `W265`（`5.500 GHz` 手动 OC）、1:1 OS CPU -> PM Core 槽位映射（`CCD0 = 0..7`、`CCD1 = 8..15`）、Core Row 0/2/4/12 及 Row 1 实测 `1.60..2.04` 非实测伏特电压确认、以及 CCD Row 0/1/2/3/4/6/8（静态元数据与写保护标志不变）。
  - **严格安全可逆实机写-回读-恢复验证（`W1–W5` 全通，`dmesg` Δ = `0`）**：`W1` 空闲风扇通道 `ch0 CHA_FAN1P`（`0 RPM`，`ch6 W_PUMP+2` 零触碰维持 `3229->3253 RPM`）模式/占空比写读复原、`W2` ENE Aura DRAM RGB `0xe2`/`0xe6` 静态写入与关灯恢复、`W3` CPU 15 `MSR 0xC00102B3` Per-Core CPPC `171 -> 170 -> 171`、`W4` 进程亲和性 `0,8 -> 0-15` 及 `W5` SMU `0x00625700` 双层写门禁硬拦截（Layer 1 `-22` + Layer 2 `-95 -ENOTSUP`、`write_attempted: false`）全部 PASS。
  - **AMD EXPO 1.1（`0x11`）解码解锁**：`gui/core/spd.{h,cpp}` 与 `gui/platformpanels.cpp` 接受 `revision == 0x10 || 0x11`（其它全部版本号仍 `-ENOTSUP`），同步更新 `spd_core_test`（62 组）、`r84_s06_core_test`（752 断言）、`regression.cpp`、`cli/tests.cpp`、`cli/test_process.py` 与 [docs/ddr5-expo-recovery.md](docs/ddr5-expo-recovery.md) / [docs/ddr5-expo-validation.md](docs/ddr5-expo-validation.md)。
  - **Zen 5 `1Ah/44h` P-state SVI3 9-bit 电压解码 + 只读 `amd-smu-read --profile granite-ridge` 与 `--help` 收口**：`gui/core/amd_pstates.cpp` 为 `1Ah/44h` 启用 9-bit SVI3（`245 + 5*vid mV`，实机 `1270 mV` / `1290 mV` / `850 mV`，`pstates_core_test` 19 组）；`gui/core/amd_smu.{h,cpp}` 与 `cli/commands.cpp` 拆分 `allowedSmuReadMessage()`/`readSmu()`，仅开放 Granite Ridge RSMU（PCI `0xb8`/`0xbc`）只读状态/元数据操作码 `1|2|5`，`amd-smu-send --profile granite-ridge` 与 `sendSmu()` 保持 100% 关闭（`amd_granite_controls_core_test` 14 组），同步完善 `--help`。
  - **`writePercoreCppc` 显式 `has*` 字段掩码修复、`applyFanChannel` ELF 锁步留证与 `port/tests/test_*.py` 同步**：针对 W3 预检发现的 `!= 0u` 哨兵无法写回 `0` 及省略 `--max-perf` 时清零 `maxPerf` 缺陷，在 `PercoreCppcState`（`gui/core/r84_s03_amd_oc.{h,cpp}`）、`cli/r9_d06_cmd.cpp` 与 `gui/r9_d06_amd_oc_widget.cpp` 引入显式 `hasMaxPerf`/`hasNomPerf`/`hasDesPerf`/`hasEpp` 掩码并补齐单测与变异验证；留证 `applyFanChannel` 寄存器 `0x09` 仅在 `mode == 0` 写入的 ELF 锁步语义；同步 `port/tests/test_*.py` 核心场景组计数断言以对齐云端 `portability / matrix`。
  - **本地与 CI 验证边界**：本地静态 Clang 受影响核心/CLI 套件与变异验证、Zig Linux x86_64 交叉编译、`port/ci/validate-local.py`（`abi_unchanged_hal_fix_pinned: true`、`docs_links: pass`、`source_archive: deterministic`）及 `check-r7-coverage.py --check` 均通过；Linux 原生 `cli_test` / `cli/test_process.py`、Qt5 GUI 回归、11 发行版打包矩阵及 `v2.0.1-r14` 实机复测均为**未运行，等 CI**。
<!-- /r14-live-9950x3d2-gui-writes-polish-2027-01-02 -->

<!-- r13-live-9950x3d2-fixes-2027-01-02 -->
## 未发布 — 2027-01-02（R13 物理机 9950X3D2 + X870E 实测修复：kmod 物理地址守卫、AMD UMC Memtime、SMU 98.87.0 只读 PBO、ASP2206 VSOC 0.5 W/LSB、`biosSmuCmd` 邮箱与 AM5 总线全链路对齐）

- **基于 `v2.0.1-r12` 在物理 AMD Ryzen 9 9950X3D2（Granite Ridge 双 3D V-Cache `1Ah/44h`，96 MiB × 2 = 192 MiB L3）+ ASUS ProArt X870E-CREATOR WIFI（BIOS 2604，Rocky Linux 8.10 `4.18.0-553.el8_10`）纯只读实测与原版 ELF 深度审计的 6 条修复主线**（实测同时确认 R12 `amd-pm-native-read` 双路径 `2452 B` `0x620205` 与 Richtek PMIC `Vin=5040 mV / SWA/SWB=1455 mV / SWC=1800 mV` ADC 延迟及双 3D V-Cache `192 MiB L3` 全部一次通过；详见 [docs/r13-live-9950x3d2-fixes.md](docs/r13-live-9950x3d2-fixes.md)）：
  - **P0 内核模块 MMIO 物理地址位宽守卫与 DKMS 清理**：`port/kmod/octool_hwio.c::mmio_map_bounds()` 新增 `#ifdef CONFIG_X86` `boot_cpu_data.x86_phys_bits` 越界检查，对超界物理地址（如 `0x0080000000013000`）在调用 `ioremap()`/`memremap()` 前即返回 `-ERANGE`，彻底消除 `__ioremap_caller()` 内核 WARNING 栈追踪（`mmio_write()` 仍严格仅 `ioremap()`，`port/abi/*` 与 `port/hal/*` SHA-256 锁定未变）；同步扩展 `port/tests/kmod-stubs/octool_kmod_stub_env.h` 与 `port/tests/kmod_stub_test.c`（`test_mmio_phys_addr_bounds`），并移除 `port/packaging/dkms.conf` 废弃 `CLEAN=` 行消除 DKMS 3.5.1 告警。
  - **P0 `r9-ddr5-mem memtime` 非 Intel MCHBAR 拒绝、AMD UMC 自动扫描解码、`0xFFFFFFFF` 守卫与 D10 GUI 对齐**：`gui/core/r84_s06_ddr5_mem.{h,cpp}::resolveIntelMchbar()` 先核查 PCI `0:0:0` 厂商为 `0x8086` 否则返回 `-ENODEV`；`gui/core/amd_umc.{h,cpp}` 新增实机 `0xFFFFFFFF` 未映射寄存器守卫（`unmapped=true, error=-ENODATA`，消除 Granite Ridge `0x11ac..0x121c` 68 项全 1 伪值）与 ELF 对齐的 `readAmdUmcMemtime()` 自动 Bank/刷新槽扫描解码；`cli/r9_d10_cmd.cpp` 与 `gui/r9_d10_ddr5_mem_widget.cpp` 接通 `--platform auto|amd|nvl|arl|gnr`、非 Intel MCHBAR 拒绝（零 MMIO/PCI `0x48` 触碰）及 SPD/PMIC/PMIC Raw `--addr auto` / Discover 对齐（含 `pmic-raw --addr auto`）。
  - **P1 Granite Ridge SMU `0x00625700`（`98.87.0`）只读 PBO / Curve Shaper 解锁与只读 `amd-smu-probe`**：`gui/core/amd_pbo.{h,cpp}` 新增 `isSupportedGraniteReadSmuVersion()` 放行 `98.84.0` 与 `98.87.0` 至 4 条只读查询（`amd-pbo-capabilities`、`amd-pbo-fmax-read`、`amd-pbo-scalar-read`、`amd-curve-shaper-read`，保留前后精确版本一致复核），同时全部 6 条 Granite Ridge 写路径严格钉死 `0x00625400`（`98.87.0` 立即 `-ENOTSUP`、零写入，`same_boot_verified=false`/`mp5_commit_verified=false`/`runtime_write_enabled=false` 不变）；`gui/core/amd_smu.{h,cpp}` 与 `cli/commands.cpp` 新增只读 `amd-smu-probe --profile granite-ridge`（`amd-smu-read`/`amd-smu-send` 继续以退出码 `2` 拒绝），`parse()` 顶层命令表与 `--emit` `1780` 份报告计数保持不动。
  - **P1 ASP2206 VSOC `0x1821` `0.5 W/LSB` 修复、`vrmread-ecram` 实证、`asusvrm` 自动 `is_amd` 与 D04 GUI 自动探测**：`gui/core/r8_bus_vrm.cpp` 在 `SafeHardwareWrite` 下将 ASP2206 Page 1 `0x96` 的 `(raw & 0xf800u) == 0x1800u` 按 `(raw & 0x03ffu) * 0.5` W 解码（实机 `0x1821` 从 `264 W` 修正为 `16.5 W`，吻合 SVI1 `16.58 W`；`FaithfulElfReplay` 仍保留原版 ELF 行为）；在 `gui/core/r84_s02a_board_vrm.cpp` 与单测中留证 X870E `vrmread-ecram` Bank 4 原始 BE16 固件行为（不加臆测缩放）；`cli/r9_d04_cmd.cpp` 为 `asusvrm` 增加自动 PCI `0:0.0` `is_amd` 识别与 `--intel` 互斥检查；`gui/r9_d04_board_vrm_widget.cpp` 首次 `pollOnce()` 自动 `checkVrm()`（零 `.h` 改动、零构造 I/O）。
  - **P0 `biosSmuCmd` 邮箱修复 + Zen 5 9-bit VID、9950X3D2 双 V-Cache、2-CCD `bycore`、增量 `clkstretch` 与 D06 GUI 对齐**：对照原版 ELF 修正 `gui/core/r84_s03_amd_oc.cpp` `biosSmuCmd` 邮箱为 `0x03b10530/0x03b1057c/0x03b109c4`（Shimada `0x03b10930/0x03b1097c/0x03b109c4`，保持 `mp1SmuCmd` 走 RSMU）；修复 Zen 5 9-bit SVI3 VID 编解码（`AmdPStateConfig::vid` / `--vid` / GUI 旋钮拓至 `0..511` 并编程 bit 32）、CPUID `0x8000001D` 双 3D V-Cache L3 识别（`l3PerCcdBytes`/`l3TotalBytes`/`isX3d`/`isDualX3d` 与 256 MiB 刷缓存安全上限）、`amdvf` Granite 分派、`bycore` 动态 `ccxCount`（杜绝 16 核 2-CCD 越界写 CCD 2/3）、`cli/r9_d06_cmd.cpp` 连续增量 `APERF`/`MPERF` `clkstretch`（`--samples`/`--interval-ms`）及 AM5 `cpufunctions` SMBus 路由；`gui/r9_d06_amd_oc_widget.cpp` 修复 `probePlatformLive()` 覆盖问题并补齐三处 `isZen5` 参数。
  - **P2 AM5 总线路由（`r9-dram-rgb`、`r9-board-eng pchsmb`）与 `nct-sio` 自动 AMD Quirk（CLI + GUI 1:1）**：`cli/r9_d01_cmd.cpp`、`gui/r9_d01_live_panels_widget.cpp`、`cli/r9_d05_cmd.cpp` 与 `gui/r9_d05_board_eng_widget.cpp` 为 `r9-dram-rgb` 与 `pchsmb` 接入 `--bus auto|amd|amd-fch-smb`（AMD 优选 Linux PIIX4 `i2c-dev` -> `ensureAmdFchSmb` `0x0B00`，零触碰 Intel `0xefa0`），并为 `nct-sio` 按原版 ELF `SIO::SIO` 自动探测 PCI `1022:14b5`/`14d8`/`14e8` 启用 `amdQuirk`（提供 `--no-amd-quirk` 与 GUI 下拉覆盖，零构造 I/O）。
  - **本地与 CI 验证边界**：本地静态 Clang 23.1.7 全部受影响核心与 CLI 套件及 17/17 专项变异验证（22/22 目标运行全击杀）、`validate-local.py`、`test_portability.py`（11/11）与 `check-r7-coverage.py --check` 均已通过；Linux 原生 `kmod_stub_test` / Kbuild / DKMS / Qt5 GUI 测试 / 11 发行版打包及 `v2.0.1-r13` 9950X3D2 实机复测均为**未运行，等 CI**。
<!-- /r13-live-9950x3d2-fixes-2027-01-02 -->

<!-- r12-live-x870e-followup-fixes-2026-12-29 -->
## 未发布 — 2026-12-29（R12 X870E + 9950X 复测修复：WB 保留内存 PM 读取、ASP2206 安全模式对齐、DDR5 PMIC ADC 延迟与 `--addr auto`）

- **基于 `v2.0.1-r11` 物理机（ASUS ProArt X870E-CREATOR WIFI / BIOS 2604 + AMD Ryzen 9 9950X `1Ah/44h`，Ubuntu 24.04）实机复测的 4 项深度修复**（详见 [docs/r12-live-x870e-followup-fixes.md](docs/r12-live-x870e-followup-fixes.md)）：
  - **修复 Granite Ridge PM 物理地址（`0x734d8000`）x86/PAT `write-back` 冲突导致 `-11`（`-EAGAIN`）**：在 `port/kmod/octool_hwio.c::mmio_read()` 中为 Linux `>= 4.3.0` 增加 `ioremap()` 失败后的只读 `memremap(MEMREMAP_WB)` 回退（`mmio_write()` 严格保持仅 `ioremap()`，且保持 EL7 3.10 与 `kmod_stub_test` 兼容）；同步在 `gui/platform/linux_hwio.cpp::LinuxHardwareBackend` 为直连 `/dev/mem` 只读路径增加无 `O_SYNC` 回退（仅在 `HWIO_BE_DIRECT` 且 `hwio_mem_read()` 返回 `-EAGAIN`/`-EINVAL` 时触发，写路径永不回退）；`port/abi/octool_hwio_abi.h` 与 `port/hal/octool_hwio.{c,h}` SHA-256 锁定完全未变。
  - **ASP2206（`R8Vrm2206`）安全模式物理遥测对齐**：`gui/core/r8_bus_vrm.cpp` 在 `SafeHardwareWrite` 下将 Page 1（VSOC）无指数 `0x96` 按 `1/16 W` 解码（`0x00E0 -> 14.0 W`），并将 `getIin()`/`getPin()` 改走标准 PMBus `0x89`/`0x97` Linear11（`0xFFFF -> 0.0`，杜绝误读 `0x8e` 温度寄存器为输入电流）；`FaithfulElfReplay` 100% 保留原版 ELF 逐指令行为；同步更新 `r8_bus_vrm_core_test.cpp` 与 `cli/tests/r9_d04_cli_test.cpp`。
  - **修复 Richtek DDR5 PMIC5000 ADC 切换通道错位 1 格缺陷**：`gui/core/r84_s06_ddr5_mem.{h,cpp}` 为 `readPmicTelemetry()` 新增向后兼容参数 `unsigned adcSettleMs = 0u`（首通道 `2×`、其余 5 通道 `1×` 毫秒级转换稳定等待）；`cli/r9_d10_cmd.cpp` 与 `gui/r9_d10_ddr5_mem_widget.cpp` 实机读取路径传入 `5u`（离线/捕获维持 `0u`）。
  - **D10 `spd-read` / `pmic-read` 支持 `--addr auto` 自动发现**：`cli/r9_d10_cmd.cpp` 支持 `--addr auto` 自动探测 `0xA0..0xAE`（SPD）与 `0x90..0x9E`（PMIC，读取全部在位槽位并输出 `detected_addrs`），同时保留省略 `--addr` 时的既有默认地址；补充 `cli/tests/r9_d10_cli_test.cpp` 全量回归（619 检查通过）。
<!-- /r12-live-x870e-followup-fixes-2026-12-29 -->

<!-- r11-live-x870e-hardware-fixes-2026-12-29 -->
## 未发布 — 2026-12-29（R11 物理机 X870E + 9950X 首次实机只读诊断修复：ASP2206、AMD FCH-SMB、Zen 5 12-bit FID 与 SMU 98.87.0）

- **首次物理机（ASUS ProArt X870E-CREATOR WIFI / BIOS 2604 + AMD Ryzen 9 9950X `1Ah/44h`, Ubuntu 24.04 `6.8.0-31-generic`）纯只读验证与 8 项实机缺陷闭环**（详见 [docs/r11-live-x870e-hardware-fixes.md](docs/r11-live-x870e-hardware-fixes.md)）：
  - **新增 `R8Vrm2206`（ASUS Digi+ ASP2206，`TypeVrm2206 = 0x089e` / `vrmCode = 0x0e` @ EC-SMBus `0x86`）**：对照原版 ELF `_ZN7vrm2206*` 精确还原双轨（Page 0 VCore / Page 1 VSOC）、`VOUT_MODE` 5 位有符号指数、Linear11、Page 0 `READ_POUT` 2 W/LSB（`(raw & 0x3ff) * 2`）及厂商 `0x8E`/`0x93` 输入遥测，补齐 `R8VrmFactory`、`checkVrm()`、`cli/r9_d04_cmd.cpp` 与 `gui/r9_d04_board_vrm_widget.cpp` 1:1 接线。
  - **新增 `R8AmdFchSmbTransport`（对照 ELF `RW_MMIO_AMD`）与 Linux `/dev/i2c-*` PIIX4 自动优选**：在 `gui/core/r8_bus_vrm.{h,cpp}` 实现 PCI `0:20:0`（`1022:790b`）+ PMIO MMIO `0xFED80300` 发现与 PIIX4 `0x0B00`/`0x0B20` 端口协议，在 `gui/core/r9_live_transport.{h,cpp}` 新增保持零构造 I/O 不变量的懒发现接口 `ensureAmdFchSmb()`，并在 `gui/platform/linux_r9_devices.{h,cpp}` 新增 `selectPreferredLinuxSmbusAdapter()`（优选 `SMBus PIIX4 port 0` / `SMBus I801`、排斥 GPU DDC/AUX、`I2C_SLAVE_FORCE` 回退与 8-bit->7-bit 地址转换）。
  - **修复 D04 `vrmread`/`vrmread-am5` 与 D10 DDR5 AMD 总线误触 Intel `0xefa0`（`-EIO`/`-EBUSY`）**：修正 AMD 主板误设 `pctx.isNvl = true` 问题；`vrmread-am5` 与 `r9-ddr5-mem`（`--bus auto|amd|amd-fch-smb`）优先走 Linux `/dev/i2c-*` PIIX4 并优雅回退 `R8AmdFchSmbTransport`，不再触碰 Intel `0xefa0`；可选 VDDIO `0x60` 缺失/不可达时不再阻断主轨 VCore/VSOC；GUI 控件（`r9_d04_board_vrm_widget.cpp`、`r9_d10_ddr5_mem_widget.cpp`）同步对齐。
  - **修复 Zen 5（`Family 0x1A`）平台识别、品牌/拓扑探测与 `fid12-x5` 频率解码**：`detectAmdPlatformContext()`（`gui/core/r84_s03_amd_oc.{h,cpp}`）结合 CPUID Leaf 1 区分 Granite Ridge（`1Ah/44h`）与共享 `1022:14d8` 的 Raphael（`19h/61h`），补齐 `0x80000002..4` 品牌串与真实物理/逻辑核数（含 Linux `/sys/devices/system/cpu` SMT 关闭 16P/16L 识别）；`percore-cppc`、`amdvf --op live-msr`/`sweep` 与 `clkstretch` 对 Family `0x1A` 启用 12-bit FID `(raw & 0xFFF) * 5 MHz`（修正 `0x438` 从 `2800 MHz` 恢复至真实 `5400 MHz`）。
  - **Granite Ridge 只读原生 PM 采集支持 BIOS `2604` SMU `0x00625700`（`98.87.0`）**：`gui/core/amd_pm_native.cpp` 允许 `0x00625400` 与 `0x00625700` 进入 `packet(5)` 严格 PM 表版本号与字节长度校验，保留前后精确版本一致性复核并修正失败快照 `platform` 标签；`amd_pbo.cpp` 与全部写路径/未验证标志位保持不动。
  - **修复 EC-SMBus NACK（`0x90`）漏检与 WHEA/README 收口**：`gui/core/r8_unported_panels.cpp` `pollEcSmbReady()` 检出 `status & 0x1F`（NACK 返回 `-ENXIO`、其余错位返回 `-EIO`），杜绝非 TRX50 主板读取残留 `EC[0,0x04]=0x54` 伪值并加固 `Am5TunersMuxGuard` 析构时序；`gui/platform/linux_r9_devices.{h,cpp}` 改为数值序排列 `machinecheck0..N` 与 `mc0..N`；修复 [README.md](README.md) 3 处过时示例（`/dev/mydev`、`diagnose`/`inventory`、`vrmread-am5`/`vrmread-ecram`）及 `apt-get install` 安装说明。
  - **不变红线**：`port/abi/*`、`port/hal/*`、`port/kmod/*` 零改动；`FlashEC` / `SlipstreamEC --live` / `0xCF9` / X870E 写保护红线全部维持不变。
<!-- /r11-live-x870e-hardware-fixes-2026-12-29 -->

<!-- r10-deep-rea-verification-2026-12-26 -->
## 未发布 — 2026-12-26（R10 深度 REA、235 函数 Ghidra 审计闭环、4,764 向量双端锁步、真 Qt5 CI 与双固件深挖）

- **Track 1 — 真 Linux Qt5 GUI 测试 CI 与元对象/弹窗审计**：
  - 新增 `gui/tests/r9_gui_tests.pro`、`gui/tests/r9/r9_gui_test_app.pri`、`gui/tests/r9/support/support.pro`、`gui/tests/r9/d01..d13/dXX.pro`、`port/ci/run-r9-gui-tests.sh`（`0755`）及 `.github/workflows/r9-gui-tests.yml`（Ubuntu 24.04 Qt 5.15 + Ubuntu 20.04 Qt 5.12.8 容器无头实跑全部 13 域独立 GUI 测试）。
  - 为 `R9SimpleCurveWidget`（`gui/r9_common_ui.h`）补齐 `Q_OBJECT` 宏，检查 D01/D02 `invokeMethod` 返回值，修复 `setSuppressDialogs(false)` 环境变量优先级，并为全量 29 处 `QFileDialog` 接入 `OCTOOL_SUPPRESS_DIALOGS` 静默门禁。
- **Track 2 — 云端 Ghidra 12.1.4 全量 235 函数语义审计与 D00–D13 深度缺陷闭环**：
  - 新增 `analysis/tools/audit-r10-ghidra-corpus.py`（18 项研究、235/235 函数、148,322 行反编译 C 代码），19 项重点差异全部闭环（`OPEN=0`, `FIXED=19/19`，6/6 安全红线通过），并在 D00–D13 落地百余处精确协议与边界修复：
    - D00–D02：完整 3 线 AMD SVI3 状态机（`r8DecodeSviCsv`）+ 41 项寄存器名表、`MB_SMB` `HOST_BUSY`/RAII 清理、`checkVrm` 扩展、`Cryo` `SetPowerLevel` 置后与 10x `0xAA` 重同步 + Linux `termios2`/`BOTHER`、`LinuxHardwareBackend` EC Bank 接线、`dlsym` Intel IGCL、`vrm192c` `float32` 及 Qt 5.15 百分度色相量化。
    - D03–D05：NVL Vcore `targetMv==0`、风扇自动模式门禁与 `0x37`->`0x36` 顺序、`FlashEC` 第二 `'-'`/双偏移 `0xE587`/`0xF436`/左补 `'0'`、`Get_AC_LL` 双精度 `mOhm`、`SlipstreamEC` `[0x200F..0x2018]` `"MB"` 扫描、PECI/SB-RMI/EC-SMBus 协议及 `LiveUsbOscTransport` FD 泄漏修复。
    - D06：统一共享 `core::R8LiveAmdSmuTransport`（SVI3/SVI2 VID 编码、精确操作码与 MP1 邮箱）、`applyAmdPState` `Rdmsr` RMW 与前置 `0xC0010015` b21/b25、`stepSlipGovernor`/`evaluateByCoreStep` 安全 DVFS 升降序、`ClkStretchDetector` 20/20 连续窗口、PBO Fmax/Scalar 与 Strix Halo 非 GPT 分支精确对齐。
    - D07–D09：`IntelCtl6BinaryProfile` 原生 `0x18f2` `u16*100`/SoA 线格式与 RMW 加载、`IntelCtl5` 192 项完整目录与 `MSR 0x610` TAU `[49:55]`、`IntelCtl6::onApplySpecificCores` 双斜率 V/F 公式（消除 `+66.7 mV` 过压）、`IntelCtl3::onApplyVLimits` 精确 ARL 域 `{0 逐核, 1, 2, 4, 6, 7}`、`onApplyFabric` 双 CCD 路由、`onApplyNpu` `0x26600` 下限、`NvlXoc` `(physId&0x1fff)<<13`、`decodeOcmbVid` 截断、`s05EncodeVfOffsetLo32` `+999/+1000 mV` 及 ARL TRL 0-based 修复。
    - D10–D13：`decodePmicVendor` JEP106 映射、`applyEcPmic2` `0x74`/`0x7A`、ARL/NVL Gear-2 与拆分 `tRDPDEN`、`DimmFlex` 尾逗号、`DDR5_CKD` 打包、Capstone 实证 `readRcdDfeErrors` PG2 `RW60` 自增 FIFO、`hedt_query` AVX2 `<<5` 与 21 款 X299 SKU、`Affinity_Thread2` AMD `Wr_Scratch0/1`、7 条 x87 f80 曲线、`eff_cal` 决胜、蓝牙有符号下溢 UB 及 I3C `updateBus`/`getBusChar` 帧布局与 `<<1`/`>>1` 移位、`performBusInit34`、24 条 HAL 错误字符串与 Slave `0x26` 处理。
- **Track 3 — 原版 ELF ↔ 重构 C++ Unicorn 双端锁步验证（4,764/4,764，0 意外差异）**：新增 `diff-r10-elf-vs-cpp.py`、`diff-r10-lockstep-board.py`、`diff-r10-lockstep-cpu.py`、`diff-r10-lockstep-mem-i3c.py` 及其 4 个 C++ 预言机（`r10_cpp_oracle.cpp`、`r10_oracle_{board,cpu,mem_i3c}.cpp`），实跑 4,764 组向量实现 **4,612 比特精确 + 152 记录在案的安全/策略加固、0 意外差异**。
- **Track 4 — 三份原版 `.ko` 指令级 REA**：新增 `analysis/tools/rea-r10-kmod-{0,1,2}.py`，实证 6.2/6.8/6.17 三份原版 `.ko` 竞态/OOB/挂死/泄漏缺陷，确认加固版 `port/kmod/octool_hwio.c` + `port/hal/octool_hwio.c` 21/21 检查全通且 SHA-256 锁定未变。
- **Track 5 — 双固件深挖与云端 8051 Ghidra 流水线**：新增 `analysis/tools/firmware-granite-opaque17.py`（解出 +11/17 无名 PM 字至 235/241 = 97.5%、总计 288/301 = 95.7% 及 +2/2 MP5 行至 30/30 100%）、`firmware-granite-unit-chains.py`（224 项生产者链分类）、`firmware-wrx90-banks456.py`（WRX90E BIOS 1405 Banks 4/5/6 103/103 远跳板全解与 Bank 0..4 映射）及 `.github/workflows/rea-wrx90-8051-study.yml`。
- **Track 6 — 确定性解析器模糊测试、静态分析 CI 与自动化发版流水线**：新增 `gui/tests/r10_parser_fuzz_{a,b}_test.cpp`（20,390+ 向量，已接入 `gui/core/r9_core_tests.cmake`）、`.github/workflows/r10-static-fuzz.yml`（`cppcheck` + ASan/UBSan + 全量 16 项 Python `--selftest`）与 `.github/workflows/release.yml`（11 发行版自动构建发布 + 5 层私密草稿保护）；新增 [docs/r10-deep-rea-verification.md](docs/r10-deep-rea-verification.md) 并更新 [docs/recovery-status.md](docs/recovery-status.md)。
<!-- /r10-deep-rea-verification-2026-12-26 -->

<!-- r9-full-parity-integration-2026-12-26 -->
## 未发布 — 2026-12-26（R9 全量 13 域 GUI ↔ CLI 1:1 对齐、实时硬件接线与 Deep REA 总集成）

- **13 域 27 项权威对齐目录与实时传输底座（Wave 0）**：新增 `gui/core/r9_parity_catalog.{h,cpp}`（13 域 `D01`–`D13`、27 项 GUI ↔ CLI 1:1 映射）、`gui/core/r9_live_transport.{h,cpp}`、`gui/platform/linux_r9_devices.{h,cpp}`（惰性 POSIX 串口/Cryo/I3C UART、`/dev/i2c-*`、`/sys` MCE/EDAC、`dlopen("libigcl.so")` + DRM `hwmon`、`sched_setaffinity`，零构造 syscall、仅增量 `-ldl`）、`gui/r9_common_ui.h`（纯 `QPainter` 曲线控件 `R9SimpleCurveWidget` + 显式写确认 `r9ConfirmHardwareWrite`）与 `cli/r9_cli_common.{h,cpp}`。
- **全量 GUI 挂载、顶栏菜单与 Qt 5.12 安全加固（Wave 1–3）**：
  - `gui/r8_panels_mount.{h,cpp}` 保留既有 Tab `0`–`8` 100% 不动，挂载 Tab `9`（`R8 Live Panels`：`D01` 9 面板 + `D02` 4 面板 = 13 子页）与 Tab `10`（`R9 Full Suite`：`D03`–`D13` 14 交互工作台），27/27 `guiObjectName` 完整挂载，构造期 0 硬件 I/O、0 活动定时器、0 弹窗。
  - 新增 `gui/r9_mainwindow_menus.{h,cpp}` 安装原版 5 组顶栏 `QMenuBar`（`Board Functions`、`CPU`、`Intel`、`DB Query`、`Others`），一键切换 Tab `0`–`10` 与全部 27 子面板。
  - 更新 `gui/r9_gui.pri` 注册全部 13 组 `gui/r9_d01..d13_*_widget.{h,cpp}` 与 `gui/r9_mainwindow_menus.{h,cpp}`；`gui/tests/regression.cpp` 增量加入 `r9MountedWindowParityAndMenus()` 回归。
  - 修复 `gui/r8_unported_panels_widget.cpp:857` 重复 `.lighter(108)` 与 `:877` `-Wvexing-parse`，并在 `gui/core/r8_amd_gaps.h:435` 为 `slots` 成员增加 `#pragma push_macro("slots")` 保护以消除 Qt 头文件宏冲突。
- **全量 Linux CLI 接线与对齐门禁（Wave 1–3）**：
  - `cli/r8_commands.cpp` 完整路由 `cli/r9_d01_cmd.cpp`–`cli/r9_d13_cmd.cpp` 全部 27 条新命令与 `--help`（0 工厂调用）并拼入 `r8HelpAppendix()`，`cli/commands.cpp::parse()` 与 71 条既有命令 100% 不动。
  - 更新 `cli/r9_cli.cmake` 与 `cli/CMakeLists.txt` 注册全部 13 域 CLI 源码、13 项域 CLI 单测及新增 `cli/tests/r9_parity_gate_test.cpp`（校验 27/27 命令、0 工厂调用 `--help`、H01 `r9-flashec --apply`/`flash` 返回退出码 3 / `-EPERM` 及 `octool-cli --help` 附录）。
- **Deep REA 35 项 ELF 实证修复与双固件深度工具（Wave 2 / 2.5）**：
  - 新增 `analysis/tools/replay-r9-board-vrm.py`、`replay-r9-cpu-mem.py`、`replay-r9-delta46-i3c.py`（Unicorn 2.1.4 + Capstone 5.0.7 实跑 `75c193b7` / `44598dc8` 机器码），实证并修复 D01–D13 共 **35** 项核心寄存器/位域/极性/缩放/协议差异（含 `ASUS_FAN_CTL` 13 项 HWM 寄存器、Nuvoton SIO SMBus/SB-RMI/PECI、`v_clamp2`/`v_clamp3` 隔离、AMD FCH BCLK & Strix Halo TDC/THM & Zen 5 12-bit FID & `1250 mV` 安全 VID、Intel OCMB `0x1c/1d`/`0x28/29`/`0x14/15` & ARL PCode `0x22` & NVL P/E 核过滤、DieSense 回归模型、DDR5 RCD 字节序 / PMIC `R1B[1]` 极性 / `EC_PMIC2` RMW、I3C `0x98` 字节 `+0x80` 对齐及 `update_bus` 帧字节）。
  - 新增 `analysis/tools/r9_rea_studies.py`（18 项 GitHub Ghidra 12.1.4 研究：`legacy_44598dc8` 233 函数 / `r8_75c193b7` 235 函数，覆盖 46/46 语义变更回调）、`analysis/tools/firmware-granite-pm241-sweep.py`（X870E BIOS 2503 301/301 导出路径分解、276/301 静态生产者，0 臆造单位）与 `analysis/tools/firmware-wrx90-8051-deep.py`（WRX90E BIOS 1405 8051 五 Bank 深度分析器）。
- **文档与本地多工具链验证**：新增 [docs/r9-gui-cli-parity.md](docs/r9-gui-cli-parity.md) 并更新 [docs/recovery-status.md](docs/recovery-status.md)。本地验证通过 MSVC 19.44 Release（`/W4 /WX`）**136/136**、静态 Clang 23.1.7（`-static`）**136/136**（`bad_dynamic=0`）+ **14/14** R9 CLI 单测、`zig c++` Linux x86_64 glibc 2.28 **37/37** CLI/OS 单元与 **17/17** 严格 Qt 5.12 桩 GUI 单元、以及 **13/13** 仓库/REA 门禁脚本。Linux 实机 Qt `gui-regression`、11 发行版打包矩阵及云端 Ghidra 研究**未运行，等 CI**；物理主板实机读写及 H01 EC 刷写边界保持不变。
<!-- /r9-full-parity-integration-2026-12-26 -->

<!-- r8-recovery-integration-2026-12-26 -->
## 未发布 — 2026-12-26（R8.0–R8.5 全量还原、总集成与云端 CI 44/44 全绿）

- **R8.1 启动路由、Raw VRM 与平台探测**：新增 `gui/core/r8_route_actions.{h,cpp}` 并扩展 `r7_global_route.{h,cpp}`，补齐 Strix Halo / GPT（`1022:1507`）、GNR-SP（`09a0..09b0`）、NVL `checkvrm`（`0x15..0x18`）、fail-closed SMBus `0x20` 状态评估、只读 Raw VRM 分数缩放与 Force Sensor 4/8 区规格分派；详见 [docs/r8-routing-and-actions.md](docs/r8-routing-and-actions.md)。
- **R8.2 内核模块 45 函数矩阵、HAL 与总线/VRM 传输层**：扩展 `port/abi/octool_hwio_abi.h`、`port/kmod/octool_hwio.c`、`port/hal/octool_hwio.{c,h}`、`Space::{Io,Ec}`、`helper_protocol`、`linux_hwio` 及 `gui/core/r8_bus_vrm.{h,cpp}`，覆盖 6.2/6.8/6.17 三版内核模块接口并更新 `port/ci/validate-local.py` 的三份 LF SHA-256 锁定指纹；详见 [docs/r8-kmod-45func-matrix.md](docs/r8-kmod-45func-matrix.md) 与 [docs/r8-bus-vrm-transport.md](docs/r8-bus-vrm-transport.md)。
- **R8.3 新增主板面板、8 个原未动功能本体与 6 板遗留缺口**：
  - 新增 `gui/core/r8_new_panels.{h,cpp}` 与纯 `QPainter` Qt5 控件 `gui/r8_new_panels_widget.{h,cpp}`（`gpt_mb`、`nvl_mb3` 双模式含 `.vro` 存取、8 区 `NVLPressureChartWidget` “Mount Compass” 零 `QtCharts` 依赖）。
  - 新增 `gui/core/r8_unported_panels.{h,cpp}` 与 `gui/r8_unported_panels_widget.{h,cpp}`，完整还原 8 个 R7 未移植本体（ARC Monitor、Cryo Cooler、DRAM RGB、Serial Monitor、WHEA Monitor、Force Sensor 4/8 区兼容视图、TRX50 `am5_tuners`、`am5_vrm_module` VCore0/VCore1）。
  - 新增 `gui/core/r8_intel_gaps.{h,cpp}`（W790/W890/Z790）与 `gui/core/r8_amd_gaps.{h,cpp}`（WRX90E/TRX50/X870E），严格保留 X870E `same_boot_verified=false` / `mp5_commit_verified=false` 与 WRX90E 1405 硬件未知项。
- **R8.4 363 个原未评分回调与长尾模块（S01–S10）**：新增 11 个核心模块（`r84_s01_rw_debug` 至 `r84_s10_i3c`）及配套文档与单测，覆盖 RW 调试、主板 VRM/工程控制、AMD OC、Intel 控制、XOC/PM 工具、OCTVB/VF、DDR5 内存、UI 工具、数据库/蓝牙边界与 I3C 协议层；补齐 `r84_s04b_xoc_pm_tools.cpp` C++11 `-O0` `static constexpr` 类外定义及 `r84_s07_core_test.cpp` GCC `-Werror=type-limits` 修复。
- **R8.5 打包/策略合规与总集成接线**：
  - `gui/core/board_panel.cpp` 汇入全部 18 个 R8 注册入口（**181** 个 R8 动作 = `119` 可编辑 + `62` 只读，与 R7 既有表 0 冲突）；`r8_core_sources.cmake`、`r8_core_tests.cmake` 与 `gui/r8_gui.pri` 保持 1:1 双向同步（113 核心 `.cpp`），CTest 扩展至 **135** 项（含新增 `r8_registry_integration_core_test`）。
  - `gui/main.cpp` 通过 `gui/r8_panels_mount.{h,cpp}` 在既有 0–8 页后挂载 `"R8 Panels"`（13 个离线安全子页）；`cli/r8_commands.{h,cpp}` 在 `cli/commands.cpp::run()` 中新增离线只读子命令 `r8-actions`，71 条既有 CLI 命令与 `check-r7-coverage.py --check` 100% 保持原样。
  - 新增总览文档 [docs/r8-recovery-completion.md](docs/r8-recovery-completion.md) 并更新 [docs/recovery-status.md](docs/recovery-status.md)。
- **Round 1 -> Round 2 云端 CI 收口修复（`459acbaf` -> `62cf10e8`）**：
  - 修复 GCC 15（`ubuntu26.04`）`-Werror=stringop-overflow=`（`gui/core/r84_s02b_board_eng.cpp:761` 改用栈数组 `out[4]` + `assign`）。
  - 修复 GCC 14/15（`el10`/`debian13`/`ubuntu26.04`）`-Werror=dangling-reference`（6 文件 9 处 `{std::make_pair}` / `{qMakePair}` 花括号范围循环改为具名局部数组：`r7_w890_platform_core_test.cpp`、`intel_uncore_core_test.cpp`、`cli/commands.cpp`、`cli/tests.cpp`、`gui/platformpanels.cpp`、`gui/tests/regression.cpp`）。
  - 修复静态 Qt 5.15.18 `-no-icu` `QFileDialog` `directoryLoaded` 竞态（`gui/tests/regression.cpp` 新增共享 `selectAndAcceptFileDialog()` 接入 `openTestFile` 与 `r7OpenFilePair`）。
- **本地 / 离线 VM / GitHub Actions CI 全矩阵验证（`62cf10e8`，44/44 全绿）**：
  - 本地与离线 Ubuntu 24.04.5 LTS VM：MSVC 19.44 **135/135**、静态 Clang 23.1.7 **135/135**（PE `135/135 bad_dynamic=0`、`-O0` ODR 链接全通）、GCC 13.3 **135/135**、GCC ASan+UBSan **21/21**、Qt 5.15.13 双后端 **634/634**、静态 Qt 5.15.18 EL8 SDK（Tab 9 13/13 子页）、`port/hal`+6/6 多内核桩（含 RHEL 9.5）及 Linux `verify_r85_packaging.py`（59/59、50 ELF、`PK-01..08` 8/8、15/15 变异）全部通过。
  - GitHub Actions CI（`codex/six-platform-panel-recovery` 提交 `62cf10e8`）：
    - [`portable core`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51817244824) **4/4 PASS**（`ubuntu-22.04` `135/135`、`ubuntu-24.04` `135/135` + `14/14` ASan/UBSan、`macos-15` `135/135`、`windows-2022` `135/135`）。
    - [`headless CLI`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51817244754) **13/13 PASS**（11/11 发行版 `el7..10`、`ubuntu20.04..26.04`、`debian11..13` + `matrix` + `gate`）。
    - [`portability`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51817244784) **26/26 PASS**（Rocky 8 `baseline` `301/301` `74,048ms`、OL7 `baseline_el7` `301/301` `95,896ms`、11/11 真实 Kbuild `.ko` + QEMU `insmod`、11/11 原生桌面打包 + `polkitd`/`pkexec` + `window-probe` + `check_elf`、确定性 `dist/octool-2.0.1-src.tar.gz`）。
    - [`controlled kmod duplicate-load probe`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51820593635)（`kmod-eexist.yml`）**1/1 PASS**（`Linux 7.0.0-1020-azure` Kbuild `octool_hwio.ko` + `insmod` + `-EEXIST` + `caps_valid: true` + `rmmod`）。
- **物理硬件未验证边界**：真实主板 VRM/EC/SMU/PCIe/I3C/SVID/PMIC 事务与实板调参均未验收，实机 SPI EC 刷写保持物理拦截边界；X870E `same_boot_verified=false` / `mp5_commit_verified=false` 及 WRX90E BIOS 1405 外部固件未知项保持不变。
<!-- /r8-recovery-integration-2026-12-26 -->

<!-- el7-recovery-bc30c4f -->
2026-10-13：本批已验证提交 `bc30c4f`，新增 **EL7（Oracle Linux 7.9 x86_64）**，并同步恢复 GUI / CLI 的 AVX2 偏移、TCC 温控、限频原因与历史清除、最大非睿频倍率和封装热事件。

- [EL7 安装与范围](docs/el7-port.md)、[整批验证交付](docs/el7-recovery-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38335611258) 4/4：各 22 CTest、291 场景组。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38335611273) 13/13：11 目标各 24 CTest、794 份 JSON、32 场景组。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38335611277) 26/26：11 目标及两个 Qt 基线各 135 项 GUI 测试，12 套匹配内核 VM。
- `dist/gui-cli-el7-recovery-bc30c4f/`：33 个安装包、固定提交源码和 SHA256。

ICCmax/VR 供电域、增强 TVB/Vmax、部分 AMD 与主板调参仍在恢复；[ICCmax 新证据](docs/intel-iccmax-research.md)没有计作已开放功能。真机调参和 Secure Boot 尚未验收。以下为历史记录。
<!-- /el7-recovery-bc30c4f -->

<!-- amd-curve-recovery-06b477c -->
## 未发布 — 2026-10-10（AMD Shimada 原始曲线查询）

- 新增显式固件 CCD/core 单次查询；每次核对 AMD family 1Ah / PCI 1022:153a / BDF0。
- 独立 B8/BC 查询通道先等待空闲，随后严格检查 response 1 和返回读取；超时、取消、身份/访问错误不发布数值。
- 界面显示原始十六进制与有符号十进制；目标改变或查询失败清空结果；曲线设置与自动核心映射尚未恢复。
- 原构造 98 路径、查询 71 场景确认原版错误后继续读、输入截断及忽略对象 BDF；新增 7 核心场景组和 3 Qt 回归。
- `06b477c`：核心 4/4、Linux 23/23；7 CTest / 56 场景组、32 Qt / 32 Python、65 分析测试、11 内核 VM、20 包、200 图。
- 后续目标列表和 setter 的静态研究独立记录，不计入上述运行时功能或测试数字。

以下保留此前验证记录。

<!-- intel-ratio-recovery-fa39af6 -->
## 未发布 — 2026-10-10（client 最大 OC 倍频与 AMD 输入绑定）

- 新增 core/cache 最大 OC ratio 的独立输入与提交，限制 1–85，完整保留电压字段；复用有界事务、锁/旧值检查及完整回读。
- 原 client 257→1 截断、忽略错误及无界等待由 108 个原指令场景复现，新实现拒绝越界/不确认失败结果。
- AMD 六个字段与原 Qt 布局/标签对应，补齐第二平台标志的来源；仍未据标签猜测 MP1/BIOS 参数语义。
- `fa39af6`：核心 4/4，Linux 23/23；49 核心场景组、29 Qt / 31 Python、11 内核 VM、20 包和 200 图。
- 后续 AMD 曲线查询另有静态记录，不计入本次生产功能/测试；四模块完整还原及真机验收仍待完成。

以下保留此前验证记录。

<!-- intel-oc-recovery-90e16fb -->
## 未发布 — 2026-10-10（Intel client offset 与后续 AMD 限制研究）

- 新增 Intel Controls 的 core/cache voltage 子页与独立 C++ 核心；仅开放 Family 6 Model B7，保持 server/VF 独立边界。
- 修改 offset 保留 target/mode/ratio，重读比较、锁检查、有界 busy、错误状态及完整回读；不重试未确认写入。
- 90e16fb 核心 4/4、Linux 23/23：45 核心场景组、27 Qt / 31 Python、11 内核 VM、20 包和 200 图归档。
- UMC 原指令实验新增 16 刷新槽各连续执行两次，已进入该生产提交的云端研究门禁。
- 本地新增 AMD 六字段槽 882 项原指令实验和 3 项回归，发现乘法回绕、MP1 命令重用、参数丢弃和无条件成功提示。
- 四模块全功能还原及真机验收仍未完成，具体阻碍集中记录在 docs/recovery-status.md。


以下为此前记录；最新生产代码及验收结果以上述版本为准。

<!-- umc-recovery-728671d -->
## 未发布 — 2026-10-10（UMC 与 CPU 拓扑恢复）

- AMD UMC 独立核心、212 描述符 / 12 分组、16 刷新槽、明确地址选择、失败清空及 JSON 保存/导入。
- 原指令 5 组字段向量及 19 组完整构造实验进入云端门禁；修正重复字段遮蔽，拒绝无有效频率的地址。
- AMD CPUID 80000026h 逐级读取，保留稀疏 APIC ID，不假定其等于固件调参编号。
- 728671d：核心 4/4、Linux 23/23；24 Qt / 30 Python、35 核心场景组、11 内核 VM、20 个包与 180 张截图已归档。
- 新增原 PStates Apply 静态证据；旧版 VID / 核心掩码问题不作为新写入实现，剩余边界见功能文档。

以下保留此前记录；本次新增功能与验证以以上链接为准。


## 未发布 — 2026-10-10（平台控制与内存主板恢复增量）

- 硬件服务增加整段事务、截止时间/取消、保留位更新、锁位/旧快照预检及部分失败报告。
- PStates 保留只读边界，显示完整 9 位 VID 和 Idd 编码；Intel 新增 RAPL PL1/PL2 与 HWP 设置及 DTS 温度。
- AMD 恢复三套明确区分的 BIOS SMUIO；Shimada 控制命令与 per-core 频率编码，拒绝不匹配身份和未知命令。
- 新增主板/BIOS、内核传感器和已有 SPD 接口；DDR4/DDR5 基础 CRC、组织/限定容量/料号及 SPD 基础时序。
- 交叉核对厂商资料修正 DDR5 x8 解码；增加固定 CRC、损坏/截断数据和 DDR4 有符号细调回归。
- `0b514bb`：核心 4/4 环境通过，Linux 23/23；十目标各 21 Qt / 29 Python，11 内核 VM，20 个 DEB/RPM 已归档。
- 四台真机未验证；其余原版调参、运行时序与板级写入没有标为完成。范围见 docs/platform-controls.md。

## 未发布 — 2026-10-09（Linux 授权、运行依赖与实际内核加载）

- 新增无 Qt 的硬件辅助程序、固定格式私有 socket、明确授权/取消；GUI 保持普通用户权限。
- Linux 系统信息与动态 CPU 亲和性独立适配，默认选择可用 CPU，提供无需显示和硬件访问的 --diagnose。
- GUI/DKMS 分离依赖；安装包声明 pkexec/polkit，辅助程序无 SUID，设备保持 root:root 0600。
- 拒绝畸形请求、截断数据和错误输出；通信失败关闭连接，不重发写操作，并明确提示写入结果不能确认。
- 十目标在干净运行环境验证真实授权客户端、拒绝、退出清理、诊断和窗口，再安装工具链验证 DKMS。
- 增加 QEMU 目标内核加载/通信/卸载；EL 从同时提供头文件和镜像的最新配对构建，修复软件源不同步。
- `88999aa` / 37923477646 完整 23/23；11 套内核启动、每目标 17 Qt/28 Python、四环境核心 18 场景组通过。
- 20 个 DEB/RPM 与源包、100 张截图、完整报告已归档到 dist/linux-integration-88999aa 和 docs/validation/linux-integration-ci-88999aa.json。
- HAL、内核实现和 96 字节 ABI 未改。剩余原版平台面板、物理硬件、交互认证、Secure Boot 和跨版本升级不在本轮通过范围。

## 未发布 — 2026-10-09（功能核心与系统后端分离）

- 将 AMD PStates 和寄存器请求/校验/串行服务提取为独立 C++11 核心，增加可替换 HardwareBackend。
- Linux HAL 与 CPUID 亲和性处理移至适配器，Qt 界面复用核心规则；未知地址空间在访问前拒绝，失败输出统一清空。
- 增加独立 CMake、13 个核心场景组及跨编译器 Actions；Qt 回归补充不可用后端和 CPUID 错误路径。
- `beb10b7` 已云端验证：独立核心 4/4、Linux 完整矩阵 23/23；基线和十目标各 13 项 Qt 测试，每目标 26 项 Python 无跳过。
- 已归档 20 个桌面阶段 DEB/RPM 包、模块/源码包与日志，见 docs/validation/refactor-hardware-ci-beb10b7.json；20 个重构文件与云端源码包匹配。
- Linux HAL、内核和 96 字节 ABI 保持原实现。Windows/macOS 仅验证核心；其硬件后端、完整平台面板与目标真机验收仍在后续阶段。

## 未发布 — 2026-10-09（NVL配置导入门禁到首个原MSR请求）

- 第三个NGU调用者确认为已连接的Load Profile槽，导出/加载完整静态报告；新fixture6381原字节
  包括加载函数、percoreoverride_en和24字节保存片段，复用固定Wrmsr叶函数，不执行真实文件/硬件。
- 保存片段固定6386字节；加载只拒绝<=6385，没有上限，直接将文件长度传read。目标到canary仅6392
  字节，超长请求由模拟器在read边界停止，未复制越界数据。tellg返回-1与无符号差值的区别单独记录。
- 精确长度的合成短读0/1/4/6385字节仍进入原percoreoverride_en→Wrmsr，捕获CPU0 MSR150首笔
  low0/high80000014的8字节请求，在libc write边界停止。未执行后续设置，不声称真实配置已改变。
- 42项刻画和4项回归通过，接入CI。源码docs/legacy-nvl-profile.md详记长度、短读、打开/关闭失败、
  受控栈前提及剩余字段恢复；覆盖台账/真机清单同步。不改生产GUI/HAL/模块/96字节ABI。
- 前一390f49b的portability37866858244完整23/23及probe37866858326成功，Linux24/50项测试
  无跳过，4325项原指令实验通过。下载13份报告与Windows除environment完全一致，记录于
  docs/validation/legacy-mmio-i2c-ci-390f49b.json。本轮新增42项的云端验证待独立归档。

## 未发布 — 2026-10-09（原I2C状态机与28处MMIO调用逐点覆盖）

- 新增完整CpmReadWriteI2CBytes5的1664原代码字节、两张6项配置表、flag/stream relocation证据。
  合成平台谓词、PCI、iostream及硬件应答，不改原ELF/生产GUI/HAL/模块/96字节ABI。
- 110项I2C刻画通过：14处写CALL均执行；读base+offset而写低offset。disable超时打印错误却返回1；
  enable/abort/idle错误返回0；接收预算跨字节累计且失败保留部分输出；外层等待无退出上限。
  6项持续等待由预算停止、4项越界索引由模拟器在load前停止，明确这些不是原函数的拒绝路径。
- 新增9项跨入口探针，把已有10个声明函数的28处32位Wr_MMIO直接CALL全部执行到原96字节请求。
  以fixture的CALL地址逐点核对，尾调用的非CALL返回地址单列，不宣称间接/inline/全部MMIO均完成。
- 5项关键回归通过，总119项加入CI。原表字段及函数位运算只作为已核实数据，不猜平台寄存器含义。
  详细参数、传输顺序、预算边界、错误/部分输出和覆盖分母写入docs/legacy-mmio-i2c.md，台账同步。
- 前一782c1f2的portability37866058532完整23/23及probe37866058548成功，Linux24/45项测试
  无跳过，4206项原指令刻画通过；下载12份报告与Windows除environment完全一致。作业、产物哈希
  及比对写入docs/validation/legacy-mmio-services-ci-782c1f2.json，I2C新增云端结果完成后另记。

## 未发布 — 2026-10-09（公共邮箱错误传播及FIVR/FCH算法）

- 继续32位Wr_MMIO直接调用者，新增9函数1723原指令字节及8字节FP常量，复用原MSR/MMIO叶函数。
  260项本地刻画通过，4项底层预期永久等待保留；6项关键回归通过，已加入portability前置门禁。
- PollMailboxReady最多10轮且每轮sleep1000us，ready首轮也睡；所有type/耗尽均返回0。
  type3检查MSR607低32位busy。MailboxRead的两对样本只在status/data低字都改变时失败，单项或
  高32位变化被接受，输出第一份样本；type3先写608输入data再写607命令，不能列入只读采集。
- FIVR两个函数重新用PCI48低32位覆盖基址，丢NVL构造的高位；spread直接OR完整input32，
  fsw原常量3.0及指令等价式q=min((uint16(input)+3)//9,1023)已逐指令复现，不猜物理单位。
- AMD FCH的32位shift宽度取模使0..31全宽mask为0，字段不变仍发送update；所有写仍传低offset。
  量化/范围异常是函数接口实验，不宣称真实UI接受这些实参。第9/10个Wr_MMIO直接调用者已到原请求。
- 详细流程、地址/常量、失败返回、输入域与限制写入docs/legacy-mmio-services.md，台账同步。
  未改生产GUI/HAL/模块/ABI；第10个I2C调用者、上层合法域和真机定义仍继续核对。
- 前一0e636d3已完成portability37865292638的23/23作业及probe37865292601，Linux24/39项测试
  无跳过，3946项原指令结果通过；下载11份报告与Windows除environment完全一致。证据保存为
  docs/validation/legacy-mmio-clients-ci-0e636d3.json，本轮260项云端结果后续单列。

## 未发布 — 2026-10-09（原内存页零地址与64位fallback数据截断）

- 新增4函数1704原指令字节，完整执行rw_memory写槽、NVL读mailbox、64位成员和底层写路由，
  复用原96字节包装器。明确Qt/系统接口与映射为合成边界，无宿主设备访问，不改GUI/HAL/模块/ABI。
- 原内存槽把解析地址存入对象基址，但两种宽度均传地址参数0；成员方法忽略基址，最后request
  data0确为0。toLong收到ok指针但未检查；返回则Applied并重连timer，底层永久等待时停在断开状态。
- 原Write_MMIO64模块路由保留64位数据；devmem路由的mov eax,ebp使8字节store只含低32位。
  模拟映射覆盖跨页offset4095，未声称真实mmap/权限或失败路径通过。原NVL读helper前后各101次
  busy预算耗尽仍写命令、读取data并返回busy；“read”不代表只读操作。
- 168项本地刻画全部符合原指令，其中8项预期永久等待由预算停止；4项关键回归通过并接入CI。
  详细地址/参数/前提/错误路径存docs/legacy-mmio-clients.md，覆盖台账及真机清单同步。
- a9de46a的portability37864116644已完整23/23、probe37864116598成功；Linux24/35项测试无跳过，
  3778项原指令刻画通过。下载10份报告与Windows除environment完全一致，jobs/artifact哈希及比对
  存docs/validation/legacy-ngu-ci-a9de46a.json。本轮新增168项云端结果后续单列。

## 未发布 — 2026-10-09（Intel NGU到原96字节请求的地址核对）

- 新增3327字节原指令fixture：NGU、两个完整ctl3/ctl6槽、NVL BIOS mailbox写、SAGV读取、
  RW_MMIO小构造/析构/读写和底层路由；复用已固定的MSR叶函数及两种kernel MMIO包装器。
- 核实RW_MMIO读加this+0x18基址、32位写不读对象，原NGU传5da0/5da4；模拟基址123450000时
  原96字节请求实际读123455da4、写5da0/5da4。完整请求留证，不修改协议或在内核中猜测补基址。
- NGU有符号上限夹255且无下限；两个槽以toUInt结果直接传int。80000000/ffffffff可保留完整
  32位NVL payload；MSR只取低8位。额外MSR读取不复查busy，NVL/非NVL附带写入顺序均保存。
- NVL mailbox前/后各最多101次busy读取，耗尽仍写并返回；完整槽仍Applied。266项原指令刻画
  本地通过，包含30项预期持续轮询和62项完整槽，4项关键回归通过。Qt解析、PCI后端及大构造器
  均为明确合成边界，未执行原/dev/mem或真实硬件。新门禁加入CI，后续云端结果另记。
- 保存NGU第三个静态调用者、该Wr_MMIO重载10函数28处直接CALL及上下文，未将它们全部计为动态恢复。
  详细规格、地址/参数/错误路径见docs/legacy-intel-ngu.md；真机清单排除尚未恢复契约的NGU试写。
- 前一7690e2a的portability37862775672完整23/23、probe37862775686成功；3512项原指令及Linux
  24/31项门禁通过且无跳过，下载9报告与Windows除environment一致。完整证据随docs/validation保存。

## 未发布 — 2026-10-09（AMD MP1、身份读取及上层失败反馈）

- 新导出2668字节原指令：完整MP1、FindPciDeviceById2、word PCI包装、两个cpufunctions短槽，
  以及五段AMD_PM_LOG身份判断/一段标志复制。复用此前1876字节SMU/PCI传输，不改原GUI/HAL/模块/ABI。
- 确认FindPciDeviceById2忽略第三参数，仅读domain0/BDF0；MP1所有候选不匹配仍继续访问BDF0。
  MP1保留重复响应/参数写、完整32位命令、一次100000微秒等待、最多21次无延迟状态读取；
  耗尽仍读输出并返回最后值，PCI失败哨兵继续传播，槽仍显示Applied。未知硬件含义不做推断。
- 局部构造标志+0x79由GPT/1022:14e8决定，再复制到cpufunctions+0xf88；初次预期误写成Shimada，
  原字节实验明确拒绝，按RIP符号地址修正并新增回归。完整构造及中间refresh未执行，不称全路径闭环。
- `_19`的十进制toInt不收ok，取第二次文字长度，负数扩展64位直达SMU两个dword；没有上层反馈。
  Qt解析为合成边界，未猜消息单位或把这些命令加入生产GUI。563项刻画及5项回归接入CI。
- 本地整套分析首次因系统临时目录权限出现2项错误，改用工作区TMPDIR后已有30项运行、3项Linux
  编译fixture明确跳过；随后5项MP1回归全部通过。工作区TMPDIR下本地源码/文档/ABI门禁通过，
  源包确定性一致；563项原指令刻画全部通过。完整无跳过结果须由Linux云端另记。
- 前一提交27d2453已确认portability37772538641完整23/23成功，probe37772538612成功；下载8份
  原指令报告均与Windows除environment一致。保留此前显示日志权限失败，不改写红色/取消run。
- 详细地址、参数、局部构造前提、错误路径及复现存docs/legacy-amd-mp1.md；新云端结果完成后追加。

## 未发布 — 2026-10-08（降权后的Xvfb日志路径修正）

- `eb35626 / 37771462578`前置Linux24项移植/26项分析和2949原指令门禁通过；桌面重跑暴露新增
  `xvfb-run -e /dev/stderr`在runuser后重新打开root管道的权限错误，Debian11/12、Ubuntu24明确报Permission denied。
  这是本轮CI诊断修改引入的问题，不归因于OCTool二进制或缺少xcb库；不签该轮完整通过。
- 改为当前非root用户的XDG临时目录中mktemp日志文件；EXIT时通过继承的stderr输出文件内容并清理，
  保留原退出码。继续保留-noreset、显示可连接性前置检查和所有真实窗口门禁，不增加权限。

## 未发布 — 2026-10-08（显示连接失败与冒烟环境门禁）

- `ac0ed66 / 37769633840`的2949项原指令门禁通过，Linux26项分析测试、21项port测试无跳过，
  下载的8份原指令报告与Windows除environment完全一致；AMD传输448项已有云端证据。
- 该轮Debian11发行GUI可见窗口通过，native GUI随后SIGABRT，原日志明确为xcb插件已找到但连接
  DISPLAY :99失败；该轮不能签完整矩阵通过。失败日志及artifact哈希随docs/validation归档。
- 根据实际连接错误及窗口探针短连接模式，给测试Xvfb添加-noreset并保留server stderr；增加启动GUI
  之前最多10秒的实际XOpenDisplay探测。启动后的GUI崩溃不重试，PID/标题/可见性/5秒持续门禁均保留。
  原失败未保留Xserver日志，reset/启动竞态仍是候选原因，未把上游不同版本的缺陷当作本次确定根因。
- 新增3项有意义的门禁回归：延迟连接、一直不可连接不启动GUI、真正SIGABRT不得重试，本地全部通过。
  Windows整套port测试另有原有tarfile ALLOW_MISSING的沙箱WinError5，4项Linux对拍测试跳过；没有
  关闭解包路径保护或把这些项算成功，完整Linux结果以修正后的CI为准。
- 整理EL8–10各层已知/未决问题及AMD两个短槽完整静态指令，修正真机清单和guard页面的历史状态措辞。
  未改原GUI、生产GUI、HAL、模块或96字节ABI，代码改动仅为CI显示准备及负向门禁。

## 未发布 — 2026-10-08（平台/UI/AMD初始化完整云端核验）

- `fa4c541 / portability37766384139`已完整23/23成功，十目标内核、重构GUI、装包及窗口均通过；
  `probe37766384207`成功。Linux分析23项无跳过，前置21项Python与46项采集生命周期亦通过。
- 下载7份原指令报告后与Windows逐项比较，除environment元数据全部一致：MMIO56、平台550、Qt607、
  MSR148、UI163、菜单592、AMD初始化385，共2501项；不把已知有界失败算作生产问题已修复。
- 作业、artifact摘要、日志与逐报告SHA记入docs/validation/legacy-initialization-ci-fa4c541.json。
  `b15a005`较早一轮因后续提交被取消，前置门禁成功记录保留；本轮完整结果包含它的改动。
- 本结果不包含后续AMD传输448项，新门禁单独触发后续完整回归；原GUI主窗口与硬件/MOK仍未验收。

## 未发布 — 2026-10-08（AMD命令传输与原libpci失败传播）

- 从三套SMU软件表继续追踪，公开16函数1,876字节原指令及固定SHA；包含SMU发送/返回、BDF位拼接、
  两种ABI桥、libpci typed访问和PCI对象字段赋值。TSC写入函数另留静态证据，不执行其硬件路径。
- 448项Windows原指令实验确认默认路径固定domain0/BDF0，find_pci_dev2并不查找设备；端口0x4d0
  连续11次忙仍写1并继续，最多10次2000微秒等待；命令完成后写0释放。
- 完整命令18次PCI写、2次读、19次1000微秒延迟，未检查写返回或轮询状态。retrieve_message2总是
  把第二次读放入输出，retrieve_message丢弃第一次读；保留低8位命令/64位参数拆分及四种配置表。
- 后端返回0且不写缓冲时，原pci_read_long自行返回ffffffff，继续透传至命令返回/输出；模拟写失败、
  零状态、单次读失败和sleep失败都不提前终止。所有真实I/O均停在明确合成边界，未赋予状态新含义。
- 新增3项故障传播回归，CI收集amd-transport.json；知识/地址/复现/未覆盖范围在docs/legacy-amd-transport.md。
  原GUI、内核模块、HAL、96字节协议均未改。云端结果完成后另附可追溯记录。
- 另存smu_cmd2的5槽8处直接CALL静态上下文、SHA和范围；两个短槽分别记录常量命令后无条件Applied，
  以及十进制toInt后有符号扩展64位。该部分没有冒充448项动态覆盖，也未猜测Ui字段单位/标志来源。

## 未发布 — 2026-10-08（AMD判断返回域与全局配置表）

- 继续追踪Shimada来源，恢复FamilyType、is_granite/is_shimada/is_gpt/is_pheonix、三个set_to函数及
  主窗口65字节调用区域，固定3,461字节原代码与117个相关全局对象初值/宽度。
- 385项本地实验确认FamilyType只能返回0/0x0f/0x11/0x13，后续0x1a及0x0b比较不可达；保留原始
  CPUID EAX位运算和PCI查询，未根据函数名/用户CPU营销型号推断实机结果。
- 恢复pheonix64项、shimada81项、gpt64项纯软件全局赋值；初始化不是互斥判断，会依次部分覆盖。
  合成多设备输入确认Shimada→GPT保留GPT未赋值的49项Shimada值，且多个缓存标志可同时为真。
- PHX探测失败不会清除已有GLOBAL_IS_PHX；新增返回域、部分覆盖、重复探测3项针对性回归。
  模拟CPUID/PCI边界，没有执行宿主CPUID、SMU/MSR/MMIO或完整构造，也未擅自修正消息值/单位。
- 详情、原地址、软件赋值表、复现和未决硬件定义详记docs/legacy-amd-initialization.md，接入CI门禁。

## 未发布 — 2026-10-08（四平台相关主板与时序分派）

- `b15a005 / 37764509798`前置离线门禁成功：Linux20项分析测试无跳过，新增UI163项/菜单592项通过，
  与Windows观测除environment完全一致；十个模块作业也已成功。记录时EL8基线GUI任务仍运行，
  不声称这一轮完整23/23。证据/日志摘要/下载SHA在docs/validation/legacy-ui-menu-gate-b15a005.json。
- 再跟进4个完整MainWindow槽及2个PCI/DMI谓词，导出3,038原指令字节；复用已固定的原PCI谓词。
  592项Windows原指令实验通过，覆盖分支优先级、未知vendor、字符串大小写/长度、合成PCI与缓存标志。
- W790菜单仅AMD拒绝后按GLOBAL_IS_GNR_SP选W790/W890各两窗口，不读主板型号；AMD主板优先查
  WRX90E/TRX50并只开tr5_mb2，之后才检查1022:14a4或Shimada，另一TR5分支额外创建两个VRM对象。
  字段+0x38的0x84/0x90及标题只记原数值/文字，未定义为寄存器地址/单位。
- 客户端主板NVL分支用VZEDC字符串选一/两个面板；Memory Timings的NVL→ARL→GNR优先级与Controls不同。
  ADL时序原来就创建intel_memtime再创建adl_timings，保留该多窗口顺序，不以一窗口一菜单作错误假设。
- 新增3项关键分派回归，全部接入CI。资料与明确未决项在docs/legacy-menu-routing.md；未读取真机，
  未执行面板构造体或硬件，也未把用户CPU/文件夹名当作DMI/PCI实测。

## 未发布 — 2026-10-08（NVL控件绑定与XOC双连接）

- 按继续离线逆向要求补齐此前Qt索引到具体控件的缺口：157成员命名片段、完整retranslateUi的
  67项文字赋值、intel_ctl6构造28个connect点及两个XOC槽，导出15,111字节最小相关原指令。
- 163项Windows有界实验通过；QString两种引用计数的控件文字一致，refcount=1路径67次释放。
  可选CU1按钮为空时只跳过1项连接，其他27项保留；全部连接再与原Qt元数据/路由核对。
- Apply GT/Apply NPU确实分别绑定此前MSR实验槽。发现同一objectName=xoc、Ui+0x460的点击信号
  同时连接两个不同槽，两者均创建nvl_xoc窗口；依据Qt源说明记录双流程条件推论，未冒充实机点击。
- 新增提取器/模拟器及3项边界/连接回归，接入portability门禁。明确局部前置状态、未执行完整构造、
  Qt翻译/窗口/硬件均为合成边界，未修改GUI/HAL/模块/ABI。细节及复现写入docs/legacy-ui-connections.md。

## 未发布 — 2026-10-08（原 MSR 栈复用与忙循环）

- `2270c6b / portability37761865986`已完整23/23成功，十目标模块/重构GUI/装包/窗口及总门禁均绿。
  Linux分析14项测试无跳过，原平台550项、Qt607项和MSR148项通过；下载artifact后与Windows观测
  排除environment字段逐项完全一致。原MSR24项有界忙循环按预期保留，不把这些已知失败称为修复。
  作业/日志摘要/报告SHA记录docs/validation/legacy-qt-msr-ci-2270c6b.json。后续UI和菜单实验另轮验证。
- 从Qt入口继续跟进intel_ctl6的完整gt/npu槽体及原Wrmsr/Rdmsr，公开4函数2,034原指令字节。
  在不预填读缓冲的实验中确认：前一次Wrmsr命令与随后Rdmsr缓冲共用栈地址，失败/EOF/短读会保留
  busy位，使GUI持续轮询。原协议/模块/HAL/GUI未改，未实际调用MSR/宿主设备。
- 148个有界用例本地通过，24个预期忙循环由2,000指令上限停止；输入空/低8位截断、延迟完成、
  write/seek/close失败仍进Applied、非busy状态位被忽略均保留原指令行为。增加3项故障传播回归。
- 发现npu查询0x80000810、最终写却与gt同为0x80000111；不依据名字擅改成0x80000811。
  ctor bool=0/1不改变这两个槽体写路径；尚未把直接槽调用当成实际按钮可触发证明。
- 静态窄模式找到174函数407处Rdmsr符号位忙循环，逐个记录地址/哈希/回边指令，不宣称全部动态验证。
  原MSR文件接口固定/dev/cpu/0/msr、忽略系统调用返回，新/dev/mydev模块不会自动重定向它们。
- 文档/复现/限制详记docs/legacy-msr-failures.md。共享模拟器增加明确有界观察选项及不执行的外部RET，
  保留原550决策实验要求正常边界；全部新实验作为portability前置门禁，云端结果待追加。

## 未发布 — 2026-10-08（Qt 元方法跳表与虚表）

- 按作者“暂不能真机采集，继续离线逆向”接续，固定原ELF SHA，解析39类Qt5 method数据和原
  qt_static_metacall指令。451个元方法索引全部到达同名类函数入口，另156边界，共607项本地通过。
- 原跳表按RIP基址+有符号偏移校验范围，关闭事件用原vtable验证；signal地址比较LEA不误当跳表。
  公开6,893字节原路由指令和相关表，不执行槽体/Qt库/硬件。未知执行、坏索引/篡改输入有拒绝测试。
- 首次尝试遇到Unicorn预翻译空边界页跨页fetch：在不执行的外部边界放合成RET限定翻译块；
  原指令不改。607项重放0个元数据/目标不匹配，添加CI门禁。Windows8项分析测试通过、3项Linux
  编译fixture因无本地Linux编译器跳过，真实Linux结果待云端记录，未把跳过计通过。
- 详记docs/legacy-qt-callbacks.md及覆盖台账；451入口不表示451函数体已恢复，元对象0方法也不
  表示面板无业务逻辑。setupUi/连接/回调体继续研究。

## 未发布 — 2026-10-08（原平台判断与 Controls 决策逆向）

- 按继续逆向要求深入原ELF平台分支，不改GUI/ABI/HAL/模块。新增28函数指令报告、83个MainWindow槽
  的直接调用清单；公开13函数3,695原指令字节，完整ELF SHA提取、固定fixture SHA复现。
- 确认isit_spr/isit_gnr_sp分别按PCI列表8086:3258恰好一行/多于一行分流，非CPUID；ARL/NVL谓词
  不查vendor。记录ReadPciConfigWord范围、RKL搜索顺序、HEDT的3251查找及列表列含义。
- 恢复is_it_asus的区分大小写子串优先级、MANGO提前拒绝及品牌fallback checkvrm；后者含EC/SMBus
  写操作，补充“硬件检查不一定只读”的启动边界。未运行VRM写入、未推断寄存器含义。
- 确认Controls优先AMD拒绝、NVL→ctl6、GNR标志→ctl5、ARL标志→ctl3，再按hwloc CORE计数和PCI
  3251分ctl2/ctl。更正仅凭截图把ctl3归入W790的可能误读。OptIn读取后输出被无条件覆盖为1，
  真实返回只取其他两条件；ctl6布尔参数之后的限制仍待追踪。
- 新增Unicorn550例涵盖原比较边界/优先级/异常向量/hwloc失败/OC组合，Windows本地已通过。
  明确所有外部库/硬件输入为合成，停止在面板构造之前；新增fixture篡改、未知执行边界负例。
  接入portability前置门禁，云端运行结果待实际完成后追加。
- 详细持久知识与复现保存在docs/legacy-platform-dispatch.md；新增docs/reverse-engineering-status.md，
  明确42,115解码函数包含静态Qt、550模拟和83入口清单不代表逆向/真机全部完成。
- `b70df08 / portability37758588798`已完整23/23成功：十目标内核、重构GUI编译/装包/窗口和总门禁均绿。
  Linux分析7项测试无跳过、550平台决策通过；下载原始artifact并与Windows550项逐项比较，
  除environment元数据外完全一致。作业与SHA记录docs/validation/legacy-dispatch-ci-b70df08.json。
  后续Qt607项与MSR148项不包含在本次提交中，独立接入下一轮回归。

## 未发布 — 2026-10-08（对拍采集生命周期与完整性）

- 接续 R9 修正采集器失效 mmap 指针及“半份日志仍有效”问题：同步跟踪 munmap/mprotect/mremap/
  MAP_FIXED，open 族按设备身份辨认别名，close/复用分配新代际；无法归属的 dup/fcntl 别名、重叠请求
  和请求期间生命周期变化拒绝整份采集，不串行化原设备请求、不改 GUI/96 字节协议/模块/HAL。
- 请求在调用前保存；坏请求指针安全拒绝，原 write 只调用一次且 errno 保留。明确拒绝失败/短写、
  驱动错误/非法完成和有界超时；不写 mailbox、不将错误伪装为结果，也不声称修复原 GUI 无限等待。
- trace v2 保持头/记录尺寸，仅正常完整收尾后提交新 magic 和精确 nrec；日志 I/O、信号/_exit/fork
  留作无效。新读取器兼容并警告 v1，在去重前拒绝失败读，新增 --check-trace，脚本在 insmod 前预检。
- 新增真实 LD_PRELOAD + 普通文件合成邮箱的 42 例回归，核对请求/结果/errno/调用次数和日志拒绝；
  接入十目标离线门禁并导出 capture-results.json。补充 v2 计数及失败重复地址输入负例。
- 设计、API 依据、限制、复现步骤详记 docs/capture-integrity.md；尚未支持直接 syscall、close_range、
  pkey_mprotect、取消/异步信号、完整并发及 capture/guard 混用。云端结果将在实跑后追加。
- `51e7b12 / 37747451242`的首个matrix门禁42例实际通过，EL8 kernel也通过42例和20项Python；
  续查发现exec子进程可能继承preload并截断父日志、输出失败可能复用旧文件。增加截断前flock和
  mktemp采集/预检/替换，新增exec子进程与尾页解除映射，现44例；真实脚本负例保证不触发模块命令。
  这两项追加修正尚待新提交回归，不用前一提交的成功替代。
- `66c6416 / 37748466169`首个matrix门禁44例及21项Python均实际通过。继续按退出顺序复查发现
  DSO析构仍可能晚发请求：保留私有日志fd/锁到进程结束，晚到请求在转发前撤销有效标记；dup2/3
  覆盖日志fd也在实际替换前拒绝，避免向被替换的新fd写撤销标记。增加2个验证实际析构顺序的负例，
  当前46例；新的回归结果另记。
- `47a843d / 37749289855`的matrix严格编译门禁失败：`ftruncate`回退结果只转void仍触发
  glibc的warn_unused_result。没有执行46例，不计通过；改为检查返回值，撤销写和截断均失败时
  显式输出必须丢弃该文件的诊断，保留-Werror门禁。
- `3920018 / portability37749651590`完整23/23成功。十目标每个46项采集和21项Python无跳过，
  460项采集的十份原始报告逐字节相同；旧56项模拟、各目标307项guard及所有离线门禁继续通过。
  每目标QtTest12项、GUI装包/发行与native窗口、11套内核和DKMS生命周期通过，EL10双窗口由
  Mutter/Xwayland承载且发行截图已查看。`probe37749651635`元数据/EEXIST/卸载成功，无硬件IO。
- 已下载20个rpm/deb、11套模块、100张截图与源码，逐文件SHA记录docs/validation/deliverables-3920018.json，
  完整job/artifact/共同采集观测/Python/探针记录在capture-integrity-3920018.json。安装包保存到
  dist/packages-3920018/，cloud源码SHA为1e149d3d85602456a96c2c32aa93be7a55c66166d1a33c6634aaf4938dd184ea。
  本地最新源码包另含收尾归档；不混同已测试cloud字节。原GUI错误恢复、真实MMIO与MOK仍未验收。

## 未发布 — 2026-10-08（模块能力握手与旧节点隔离）

- 修复R9“read/mmap即认为支持全部扩展”的假设：增加旁路只读GET_CAPS_V1 ioctl，32字节固定宽度
  元数据，完整初始化保留位，未知命令ENOTTY、坏指针EFAULT；不改变原96字节MMIO协议及旧GUI。
- HAL在mmap前核验能力，按已报告命令族启用module，拒绝非法/缺失应答；部分能力缺失的特权族
  返回NONE，不向未知驱动发扩展命令。无模块EC后端从误报direct改为NONE。
- 对拍--old显式选择新增legacy-MMIO入口；--new与GUI继续要求能力查询。保留CPU本地无特权后端
  和显式注入transport约定。添加10类能力负例、部分能力和legacy隔离回归，DKMS携带新公共头。
- 受限加载探针扩展为实际open/ioctl/close元数据检查，核对ENOTTY/EFAULT，不发硬件请求；原始
  EEXIST/设备注册/显式卸载门禁保留。具体接口、升级注意、真机复现详记docs/module-capabilities.md。
  本轮含能力查询的云端结果待运行，未以此前PCI/EC回归代替。
- 接续逆向以三份固定SHA旧.ko的DWARF、fops对象字节及重定位交叉确认：unlocked_ioctl和compat_ioctl
  均为零且无重定位，read/write等回调则有真实重定位；不能把ET_REL内的零直接当作空指针。
  新增只读audit-legacy-fops.py并对原三份输入实跑，证据在docs/validation/legacy-fops-capabilities.json。
  这支持旧节点显式MMIO入口的设计，不冒充装载旧模块后的ENOTTY实测。
- `f2142e4 / portability37741335600`完整23/23成功，十目标所有新旧离线门禁、GUI构建/安装/窗口和
  DKMS生命周期通过；每目标QtTest12项、guard307项；EL10双窗口由Mutter/Xwayland承载。
  `probe37741335727`真实caps-v1返回32字节/0x3f，ENOTTY/EFAULT均符合预期，EEXIST/close/卸载通过。
- 已下载十目标20份rpm/deb与11套模块和完整日志/截图，包复制到dist/packages-f2142e4/并附SHA256SUMS。
  回归JSON及逐文件哈希分别在docs/validation/module-capabilities-f2142e4.json与deliverables-f2142e4.json；
  cloud源包SHA为8395496120c37862893a01b848deef6297470e103b3056de778fb487e2205d1f。最新文档源包另生成，
  不冒充cloud字节相同。原完整ELF56项观测复跑与上轮一致。收尾只增文档及本地已实跑的只读fops审计器。

## 未发布 — 2026-10-08（接续修复 PCI/EC 协调与端口线程权限）

- 接续全面复查R7/R9：PCI自有CF8/CFC锁无法协调系统访问；改用公开pci_get_domain_bus_and_slot、
  pci_cfg_access_trylock及pci_read/write_config_*，访问忙返回EBUSY，不存在返回ENODEV；转换PCIBIOS
  状态并平衡unlock/put，错误不发布读值。pci_user_*无公共头声明，未复制私有原型。
- EC删除固定端口和关中断长轮询，使用ACPI ec_read/ec_write（第一个已注册EC）；请求index/value
  在u64域验证，CONFIG_ACPI关闭返回EOPNOTSUPP、无设备/事务错误如实传递。使用Kconfig能力宏和
  实际headers/modpost门禁，不新添内核版本判断；class_create探测不变。四主板EC定义仍未推断。
- HAL移除handle级io_ready缓存，直接端口操作每次在当前线程iopl，失败不发IN/OUT；更新线程约定。
  旧GUI的直接访问、96字节请求与MMIO成功邮箱协议保持原样。
- 新增生产PCI/EC适配器替身测试（含无ACPI构建）、真实HAL跨线程/撤权端口替身测试；接入原有
  make check和十目标CI。DKMS/rpm/deb/独立安装脚本携带新适配头，源包/Git排除新增测试二进制。
- 原因、内核源链接、API边界、验证方法详记docs/bus-coordination.md；真机清单与知识入口同步。
  本轮Linux实编/运行尚待云端执行，不将此前全绿结果冒作新代码通过。
- Windows静态ABI/文档/可重复源包检查通过；19项Python为16通过、2项Linux工具跳过、1项已知
  Python3.14 tarfile沙箱路径PermissionError，未禁用安全filter。C回归以云端实际执行为准。
- `60b6975 / portability37740064106`完整23/23成功，EL8日志确认三项新增C回归、19项Python无跳过、
  4.18 vendor headers与modpost实际成功；EL10 QtTest12项及Mutter/Xwayland双窗口通过。
  `probe37740064025`实际加载/精确EEXIST/卸载成功（此提交尚未打开元数据设备），模块SHA和全部
  job/artifact/重点日志归档docs/validation/bus-coordination-60b6975.json。

## 未发布 — 2026-10-08（全面复查与边界修正）

- 按作者“先全部复查”的要求暂停新增加载路径研究，以 `30423b7` 为基线审阅 ABI/kmod/HAL、GUI、
  运行时、DKMS/rpm/deb、CI、对拍、逆向提取和 EEXIST 探针。再次获取 Actions 原始状态/重点日志，
  确认基线 portability37734700829 的23项及 probe37734700805 成功，明确容器/真机边界。
- 修复模块与 HAL 的 MMIO 单页映射越界：模块按 phys+width 请求映射，HAL 包含 offset+width，
  公共调用检查地址加宽溢出。保持单次对应宽度读写，不改变96字节请求、MMIO操作码或原GUI调用点。
- HAL与模块在访问前校验PCI宽度1/2/4、BDF、自然对齐及首256字节，避免直接pread/pwrite越过局部
  uint32缓冲及模块offset截断。模块验证u64字段后转换；新增无硬件负例要求非法参数不产生任何IO。
- 模块token必须恰好读8字节，失败/短读释放mmap/fd；HAL对非法非零完成字返回EPROTO，合法负errno
  如实返回且不覆盖输出。增加失败token、非法完成字、跨页替身与原CPU/token字段的真实传输回归。
- 对拍在打开前拒绝同一字符设备和别名；第二次old读取失败不再算volatile，有未解决读取失败或
  volatile-oob时退出2，硬分歧优先1。加入selftest和Linux输入负例，不用一个stable match掩盖其他失败。
  capture只在完整done=1时记completed，保留write errno；旧trace读入另核验wrote=96/done=1。
- EEXIST探针增加节点存在和显式卸载成功门禁，记录module_unload_succeeded；已有/dev/mydev则拒绝
  打扰。探针仍只使用授权研究分支的临时runner，无寄存器访问。
- 统一校正“旧GUI可直接替换”“签名后始终可用”“采集无时序影响”等过强表述。详细报告
  `docs/review-2026-10-08.md`列明PCI/EC系统驱动协调、HAL能力握手、iopl线程缓存、capture生命周期、
  旧GUI错误/加载协议、MOK和真机待验事项。未推断任何未确认的面板值或硬件定义。
- 本地完整ELF和固定fixture分别重跑56个预期观测，导出fixture逐字节一致；Windows测试权限错误和
  Linux编译器缺失导致的跳过如实记录，不计作成功。修改后的完整云端回归待运行后追加。
- 复查后接续研究重新从固定SHA完整ELF解码两个loader函数，与已有指令逐项一致：初始化在标志为零
  时固定按peter_kernel.ko→old→new尝试，非按内核版本选文件；open失败只记录后继续fstat，且
  fstat/malloc/read未核验返回。由此收窄交接为优先提供第一个有效候选，不能依赖缺失文件兜底。
  地址/函数哈希/边界记录在`docs/legacy-module-handoff.md`和`docs/validation/legacy-loader-review.json`；
  没有执行原GUI或制造真实模块失败，不冒充EL启动突破已验收。
- `a9ffbcd / portability37737505060`完整23项全绿：十目标模块、GUI、rpm/deb安装、窗口和DKMS生命周期
  均通过；EL8 kernel日志确认19项Python无跳过，新增HAL边界/对拍负例实际执行，EL10 QtTest12项与
  Mutter/Xwayland发行/native两个窗口通过。原有56个模拟观测和每目标307项guard门禁继续通过。
- 同一提交`probe37737505020`实际加载新模块、返回EEXIST并显式卸载成功，module SHA为
  `ce6d397ec87033c2fc585659da3f830e084cad13be5e3850addbbbedff9438e6`，class/devnode均可见。
  完整状态、artifact digest、重点日志摘要与探针JSON归档`docs/validation/review-fixes-a9ffbcd.json`。
  仍无硬件IO、目标EL运行内核、固件MOK或旧GUI主窗口验证；收尾只追加文档及静态证据。

## 未发布 — 2026-10-08（原版 GUI 模块重复加载接入研究）

- 将旧 GUI 模块启动从“仅预载 DKMS 模块”推进到双端调用链：固定原 ELF 的 syscall(175) 调用点、
  errno==EEXIST 条件和 `MY_KMOD_LOADED` 写入；核对上游 Linux v4.18、v5.14、v6.12 源码中的
  签名/ELF/模块元数据检查与同名模块 EEXIST 检查顺序。
- 得到一个不注入 syscall 返回值的候选交接：旧 GUI 目录中的旧文件名指向当前内核有效、签名后未改写、
  未压缩、内部名 `octool_hwio` 的 DKMS `.ko`，从而使旧 loader 可通过其原有成功/EEXIST 分支置位。
  明确保留 `CAP_SYS_MODULE` 的重复加载前置检查，以及旧 GUI 对 `CAP_SYS_RAWIO`、CAP_SYS_ADMIN、
  root-only `/dev/mydev`、直接 iopl/MSR/端口路径的依赖；预载模块不等于普通用户可运行。
- 静态审计新模块 `hwio_init()` 只创建 chrdev/cdev/class/device，不触碰硬件；据此新增受限触发的真实
  内核探针：以当前 runner 加载实际项目 `.ko`，对相同磁盘字节调用 `init_module`，严格要求 EEXIST，
  并采集内核、vermagic、SHA、class/devnode 状态。workflow 只支持手动触发或专用研究分支 push，不接入
  普通主分支 push/PR，避免自动把 PR 模块装进 runner。
- 接入候选、脚本、复现方法、内核源链接、权限条件与真机步骤见 `docs/legacy-module-handoff.md`；
  更新启动分析、验收清单与 docs 索引。
- `0553574 / kmod probe 37732862984` 实测通过：Ubuntu24.04.5 runner / Linux6.17.0-1022-azure
  实编并加载 `octool_hwio`，class/devnode 注册可见；相同 `.ko` 字节第二次 `init_module` 返回 errno17
  EEXIST。模块 SHA、vermagic、runner、artifact digest 归档于
  `docs/validation/legacy-kmod-eexist-run-37732862984.json`。镜像未签名，无 Secure Boot/MOK、EL vendor
  backport、旧 GUI、真实 mailbox 或物理硬件验证；这些范围继续列为待验。
- 更正探针首步记录：初版 JSON 将 `insmod` 标签写成 `finit_module`，但没有 syscall trace 支持该具体名称；
  文档和归档 JSON 现只记录可证实的命令成功。第二次 `init_module` 是 C 探针直接调用并实测 errno=17。
- 更正后的 `a1b0e61 / kmod probe 37733259162` 复跑成功，内核与模块 SHA 保持不变，明确记录首步 syscall
  未 trace，第二步仍为 errno17；artifact digest 为 `sha256:27c66da4371c5500ac41063d6cd0d0377604357214579f5debb80524ea974e14`。
- 文档归档提交 `0f01f2e` 后再次触发 `kmod probe 37733967112`，真实 runner 重复加载探针仍通过；
  保持同一 kernel/module SHA，明确输出 `insmod` 底层调用未跟踪、第二次 `init_module` 返回 errno17。
  artifact `11531185654` / digest `sha256:da879d5d88ca7abae12e75879851f86ae9b7d123cf688901d6e1803a93fa22fd`，
  逐字段结果归档于 `docs/validation/legacy-kmod-eexist-run-37733967112.json`。
- 同一提交的 [portability run 37733967175](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/37733967175)
  23/23 job 成功：十目标内核/DKMS、十目标 GUI/包安装/窗口冒烟、EL8 GUI 基线、离线与 ELF/mailbox 门禁均通过。
  本次提交只增加研究结果文档/JSON，没有修改 GUI、ABI、HAL、模块或生产打包源码。完整 job ID、结论、
  artifact 名称/ID/digest/到期时间已归档于 `docs/validation/actions-run-37733967175.json`。

## 未发布 — 2026-10-08（原机器码原生执行与错误保护层）

- 继续研究原包装函数缺少错误出口的问题。新增可选 mailbox-guard.c，在已核实的动态 write 边界
  检查失败/短写/高位错误/非法完成值和完成超时，输出诊断并退出74；成功仅透传一次原请求，
  不改96字节、结果、完成字、GUI调用点、HAL或模块，不把失败转为伪造读数。
- 保护层用程序头加载基址、八个原函数字节及准确write返回地址限定匹配；无关调用者透传。
  记录其不解决内核write阻塞、旧模块结果发布竞态、全局请求并发、冷启动和硬件识别等边界。
- 新增原生测试工具与合成后端：将已授权公开的664字节原指令逐字节链接入微型测试ELF，
  对比未保护PIE和保护后的PIE/非PIE/显式ld.so；初版291项逐条核查请求及错误结果。
  后端只访问匿名内存和虚拟fd，不执行原完整GUI或任何硬件访问；代码完成不代表云端通过。
- 新增只读权限 legacy-guard.yml，EL8编译一次后用于EL8/9/10及Ubuntu22.04；每次main推送、PR
  和手动触发都会运行；portability十目标kernel阶段也以nobody运行相同测试。
  保护层暂为实验产物，不自动改变现有发行包/旧GUI启动器。复现步骤和边界详记
  docs/legacy-mailbox-guard.md；实际云端结果待运行后追加。
- 首次独立运行37730137601的EL8编译及GLIBC上限检查已完成，但runner在已chown给UID10001
  的输出目录写builder-image.json时被拒绝，任务失败且未发布构建产物。修正为先记录镜像、
  再转交输出目录所有权；不提升执行容器权限。首次失败保留，不计为跨发行版执行成功。
- 正式37730136773的EL8未保护PIE/保护PIE均完成，但非PIE首例SIGSEGV。实际下载ELF发现
  binutils2.30默认0x400000 text与原始低地址段混排，生成从0开始的LOAD/0x40 PHDR。
  修正测试链接布局为非PIE text-segment=0x10000、max-page-size=0x1000；不修改原机器码，
  不降低mmap_min_addr。新增拒绝低地址LOAD/W+X/可执行栈门禁，加入16项非PIE未保护基线，
  每目标现为307项；修复后云端结果见37731171839。
- [云端实测37731171839](docs/legacy-mailbox-guard.md)：EL8构建及EL8/9/10、Ubuntu22.04四个
  原生glibc执行job全绿，同一EL8构建guard在四者各通过307项，保护库符号上限<=GLIBC_2.28，
  SHA-256均为57ca919e302573ca954a64bb69936c64845bd4fc00f426f2455766117d201d2c。
  支持原错误/无应答路径在原函数忙等前诊断并fail-fast，成功请求仍原样返回。这是保护层模拟验证，
  不代表完整旧GUI、真实内核模块、硬件、并发、Secure Boot或真机主窗口通过；逐项记录在
  docs/validation/legacy-mailbox-guard-run-37731171839.json。

## 未发布 — 2026-10-08（MMIO 邮箱逆向续查）

- 新增只读 audit-legacy-mailbox.py：沿用现有 GUI 审计器，增加 ET_REL 按节重定位指令证据及 DWARF
  成员偏移，固定原 GUI 和三份旧 .ko 的 SHA。归档 13 个 GUI 函数、每模块 17 个函数；模块不装载、
  原字节不进入 Git/公开产物。新增真实编译器 fixture，验证不同函数节同偏移不会串重定位。
- 新增 Unicorn 2.1.4 有界模拟器，仅执行八个原 MMIO 包装函数的未改字节，write/邮箱均为合成。
  本地 Windows 已通过 56 个行为核查；精确核验 96 字节、保留字段、令牌、写值截断及实际返回分支。
  确认原版等待完整 64 位值 1，而非任意非零；不检查 write 返回，无超时。
- 发现当前新模块 rc 高位编码与旧 GUI 等待条件不兼容，合成 ENOMEM 完成字使全部八函数达到
  512 指令上限仍在轮询。HAL 的非零等待和采集器 completed 判定无法证明旧调用者兼容。
  这是尚未修复的缺口，不用清零 errno 隐藏失败；本轮不改生产 GUI、ABI/HAL、kmod 或打包行为。
- 三份旧模块 mmap 均经同一 file.private_data 指向同页，第二映射不是另一种 mailbox；DWARF 与
  指令字段偏移相符。原初始化三次 pagemap 计算的结果没有送入请求，实际 token 来自 read 前 8 字节。
  记录未核验 read 和失败 mmap 泄漏；fallback 虽不支持任意长度，但实际四处直接调用仅用 1/2/4/8，
  没有据此误认 SMBIOS/平台页面崩溃原因，也不推断面板单位。
- 核对旧模块 mem_read32：6.8/6.17 样本先 done 后 result，6.2 样本反向；记录潜在并发读取风险，
  未声称真机已复现。历史兼容指南、当前验证状态和真机清单同步收窄结论。
- 新增独立 legacy-mailbox.yml，复用已经获授权的草稿 ELF，在非 root、无网络/能力的容器模拟；
  仅发布 JSON，保持生产和原版 GUI 严格窗口门禁。云端模拟及本次回归尚待运行。
- 自动审批拒绝含约 1 MB 派生反汇编证据的公开提交/推送，认为既有草稿 ELF/日志授权不包含该公开范围；
  未执行 git add/commit/push。已询问作者是否公开，或仅保留本地。继续完成本地核查与可审阅源码包。
  56 组 Windows 模拟通过；3 项 Linux 编译器 fixture 明确跳过。文档链接、ABI 固定哈希与可重复源包门禁通过。
- 作者随后明确选择“①允许公开反汇编证据及模拟结果，继续云端测试”。据此恢复公开派生证据与研究工具，
  继续使用现有草稿 ELF 执行云端有界模拟和完整十目标回归；原始 ELF/.ko 公开范围没有扩大。
- 后续自动审批认可证据公开授权，但要求移除新研究工作流的 contents:write；已收紧为 contents:read，
  由实际云端执行核验草稿样本读取，不因新增研究任务扩大仓库写权限。
- `d0c6913` 已公开提交全部派生分析；`legacy-mailbox 37724202337` 的只读草稿下载实际 HTTP403，
  尚未执行模拟。根据这个结果采用权限更小的方案：公开八函数测试样本共 4,144 字节，仅含 664 字节
  已授权函数指令及必要地址；保持 contents:read，删除下载/令牌/asset_id，完整原 ELF/.ko 不公开。
- 增加完整 ELF 导出与固定 SHA 样本导入，两种模式的 56 个观测结果在本地完全相同；导出样本逐字节相同，
  保存完整 ELF 提取模式与样本模式的分别证据。云端验证样本哈希，原 ELF 整体哈希在本地导出时验证。
  同一 56 例接入每次 push/PR 的 matrix 门禁和 JSON artifact，不把复现已知失败分支称作兼容性修复。
- `d0c6913 / portability 37724109109` 的 23 项已全部成功，三个真实 ELF/ET_REL fixture 在 Linux 实际执行；
  十目标模块、GUI、打包、安装和窗口门禁继续通过。该轮尚不包含新加的公开样本 56 例自动门禁。
- `0e11ed3 / legacy-mailbox 37724841275` 使用只读公开样本方案成功，受限 Linux 容器实际跑完 56 例。
  同提交 portability37724823205 的 matrix 新门禁也已通过；分别下载两份真实 artifact，和 Windows
  完整 ELF/公开样本模式逐项比对，全部请求、返回值、停止地址和指令计数相同。每份 24 例返回、
  32 例达到指令上限，后者是已知调用者行为，不是原 GUI 错误兼容性修复。原始 JSON/镜像/哈希归档 docs。
- `0e11ed3 / portability 37724823205` 最终 23/23 成功，新模拟门禁与三个真实编译器 fixture 全过，
  kernel/desktop 精确覆盖十目标，23 份 artifact 的元数据与 digest 已归档。相比本轮起点 917b986，
  GUI、ABI、HAL、kmod、packaging、port/tests 未改；收尾仅补充实测证据与文档。

## 未发布 — 2026-10-08（EL8–EL10 原版启动/权限研究）

- 接续 9 月 30 日结果，校验原 ELF SHA 不变。扩充只读 ELF 审计：显式选择零长度 NASM
  STT_NOTYPE 标签，按同节下一符号/节末报告有界字节跨度，不把它们当作推导出的函数边界；
  增加命名对象 BSS 初值与函数内 RIP 相对基址引用。原有 42,115 函数统计口径不变。
- 新增可复现 audit-legacy-privileges.py 和 docs/validation/legacy-privilege-analysis.json，
  20 个函数、15 个汇编区间、MY_KMOD_LOADED 的 13 处引用。新增不执行的真实汇编 ELF fixture，
  覆盖同址别名、边界、节末、截断指令、数据节拒绝和对象初值/引用。
- 确认 my_iopl 使用内联 syscall 172，原端口访问是直接 IN/OUT，MainWindow 不检查 iopl 返回；
  setuid/setgid 也有直接 syscall 路径。仅替换 libc 符号不能迁移全部硬件访问。
- 确认原 MSR 包装不检查 open/lseek/read/write，读取失败会继续使用未初始化的栈缓冲区；
  不据失败数值恢复传感器单位。启动中的 en_ec_decoding/SIO 分支含实际写调用，不能称为只读冒烟。
- 确认原模块握手依赖 BSS 标志及旧 .ko 文件名；只有 init_module 成功/EEXIST 后才打开设备。
  修正历史文档把“MMIO 兼容”直接外推为“预载新模块后原 GUI 必然接入”的表述。
  当前内核签名模块按旧文件名提供只是待真机验证候选，未增加自动加载或修改生产包。
- 根据 Linux 上游源码区分 MSR 读/写 lockdown 路径与 HAL 项目策略；不是新增版本号条件。
  记录私有普通用户 launcher 与 root/LD_PRELOAD parity 捕获流程不能直接拼接，真机清单同步。
- 为独立 EL 诊断添加可选 strace 系统调用观察，保持 UID10001、零 capabilities、无设备/网络、
  原 ELF 不变和严格主窗口门禁；增加实际权限/CPU 掩码记录。初次提交时云端新结果尚待执行。
  本轮没有改 GUI、ABI/HAL、内核模块或其打包源码；详细结论见 docs/legacy-el-privilege-analysis.md。
- `268ac92 / legacy run 37716693694`：新增两个 ELF fixture 测试通过，三条 EL 诊断均成功跟踪原 ELF。
  每目标 4 次 NASM 直接 iopl + 1 次 libc iopl 都返回 EPERM，setuid/setgid 也为 EPERM；
  maps 重定位后直接 syscall 返回地址精确对应 0xa7d6ef。CapEff/CapBnd 为 0，NoNewPrivs=1，
  Seccomp=2；不能把受限容器的 EPERM 归因为目标机 lockdown。
- 三目标目标 PCI config/原始 SMBIOS 入口和 /dev/mem 均为 ENOENT，未在对话框前观察到模块加载或
  /dev/mydev 打开，所以模块握手结论仍单独标记为静态分析。加载器返回 0、无混入宿主 .so，
  三张 Not supported 截图与此前相同；严格 GUI 门禁继续失败，不把诊断观察成功冒充主窗口通过。
  全部原始跟踪和 maps/result 进入 docs/validation，原 ELF 和私有库仍不进入公开源码或产物。
- 同一 `268ac92 / portability run 37716682302` 共 23 项全部成功；十目标模块/DKMS、GUI 原生构建、
  rpm/deb 安装与真实窗口、既有离线门禁和新增 ELF fixture 均通过，job/artifact 证据已归档。
  按本轮起点 b43578d 比对 GUI、ABI、HAL、kmod、packaging 无差异；本地源码门禁确认哈希、
  docs 链接和源码归档可重复。收尾仅补充实测证据与文档，不改变研究工具或运行逻辑。

## 2.0.1 — 2026-09-30（未发布，十目标 CI 通过，待真机验收和后续面板恢复）

### 原版 ELF 的 EL8–EL10 兼容性继续分析

- 按作者要求回到原 Linux ELF。新增只读 elf-runtime-audit.py，按 GNU 版本表、PLT/GOT
  重定位与 Capstone 解码定位运行库依赖。42,115 个函数范围、1,195 个动态导入、0 个解码缺口；
  docs/validation/legacy-el-runtime.json 保存 111 个相关导入及 14 个启动/硬件函数证据。
- 把 hypot@GLIBC_2.35 追到静态 Qt 的 QLineF::length/unitVector；把 EL8 的
  GLIBCXX_3.4.26/28 追到 filesystem 和 Qt PMR，3.4.29 异常函数有 1,087 处静态引用。
  因此不采用替换 soname、改版本字符串或只补 hypot 的方案。
- 原版通过 /proc/self/exe 定位模块和 chdir；新增私有加载器与原 ELF 同目录的运行库实验，
  从 Ubuntu22.04 包取得配套加载器、glibc 与完整依赖闭包，不改原 ELF、不写宿主系统库，
  不将 LD_LIBRARY_PATH 传给子程序。记录依赖闭包、库哈希、包版本和运行中 maps。
- 新增独立 legacy EL runtime diagnostic 手动矩阵：Rocky8/9 Xvfb、Rocky10 Mutter/Xwayland，
  UID10001、无 capabilities/设备/网络；固定旧 ELF 哈希，草稿附件鉴权取样且不公开原文件。
  Work Tool 持续可见才通过，对话框不冒充成功。初始提交云端待跑，结果追加 docs 与本日志。
- 新增真实 ELF fixture 测试 PLT、CET PLT、-fno-plt GOT 及版本化数据导入；协议和生产 GUI
  均未改动，既有十目标门禁继续保留。详细路径和限制见 docs/legacy-el-compatibility.md。
- 原 ELF 的 GitHub 草稿附件上传被自动审批拦截，文件尚未上传；已询问作者该具体文件的
  外传授权。在答复前仅继续源码/文本证据和分析工具回归，不绕过拦截传送原文件。
- 作者随后明确允许该 ELF 上传并测试；草稿 asset 600130240 的 SHA 与输入一致，匿名读取
  release/asset 均 404。8854069 / run 36674306980 完成：EL8/9/10 私有加载器均成功，72 个
  配套库文件，maps 没有宿主 .so；三目标均出现 Error 对话框，主窗口门禁保持失败。
  新增截图采集以核实对话框内容；发现 ldd 报版本缺失也可能退出 0，补充错误文本记录。
  EL8/9 缺 Fontconfig 默认配置，补齐私有字体配置路径；没有修改旧 GUI/硬件调用或协议。
- 19d38f9 / run 36674725439：三目标字体错误消失，截图确认均为 Not supported!，不是加载器
  报错。进一步反汇编确认 check_if_amdv 实际取 PCI 00:00.0 offset0，非 CPUID；isit_adlv
  取同设备 vendor/device ID，之后才是主板/DMI 判断。不能凭函数名选择 CPU 仿真来验证此分支。
  新增 5 函数逐条指令证据及原生 CPUID、只读 PCI/DMI 身份采集，保留旧程序与失败门禁。
  docs/legacy-el-compatibility.md 记录完整数值条件、私有/原生库版本和三张真实对话框截图。
- 8854069 / portability run 36674187756 与 19d38f9 / run 36674723621 均完整 23 job 成功；
  重构基础版十目标继续全绿。原版的独立 legacy 诊断是失败结果，未混入或冒充生产 GUI 成功证据。
- e573b19 / legacy run 36675803213：EL9 实际为 AuthenticAMD、EL10 为 GenuineIntel，均没有
  00:00.0 sysfs 节点、DMI 为 Microsoft Virtual Machine，仍是 Not supported。EL8 此轮在 dnf
  阶段遇到跨仓库镜像元数据不一致（gcc29 缺 libgcc/libgomp29），没有运行 GUI；官方确切 RPM
  HEAD 均 200。诊断镜像改为同一官方 BaseOS/AppStream 入口并清理元数据，待复测。
- 原样本 PT_GNU_STACK=7(RWE)，十目标已归档重构 GUI 均为 6(RW)。生产 ELF 检查新增程序头
  解析、唯一栈声明及禁止 PF_X 门禁，避免后续汇编恢复引入 EL 策略兼容性问题；未修改原 ELF。
  Windows 离线测试 18 项中 17 通过、1 项 Linux-only 跳过，实际 EL8 GUI 新门禁通过。
  SELinux 是否拒绝旧程序需真机 AVC，已补充身份/权限/策略验收步骤，未据此宣称默认 EL 必然拒绝。
- 446ff37 最终代码复测：portability run 36676590930 的 23 个 job 全部成功，新增 GNU_STACK
  门禁实际用于 EL8 发布构建及打包，原有十目标内核/GUI/包/窗口和离线协议门禁保持通过。
  legacy run 36676593044 的 EL8 仓库问题修复；三个原版任务均成功装载配套库、字体正常、无
  宿主 .so 混入，但均因 Not supported 对话框未进入主窗口而失败，结果与正式重构版分别归档。
  三目标最终截图与第二轮字节相同。整个本轮 gui/、port/abi/、port/hal/、port/kmod/ 无内容改动。

### Windows 包取得与 GUI 第一阶段重构

- c48a38f / run 36670288030 首次完整全绿，2026-09-30 04:53:35 UTC 完成：23 个 job 成功，
  包含十目标 kernel、十目标 desktop、EL8 baseline、matrix 与 gate。十目标各 12 项 QtTest 结果全过，
  HAL loopback/真实 transport 包装/parity selftest 与 17 项 Python 测试继续为门禁。
  EL10 实测 Mutter49.4/Xwayland24.1.9，发行/native 两个窗口分别保持可见通过，错误 PID 不被接受。
  保存每目标镜像 digest、11 个 kernel release、GUI/模块包及日志哈希；真机 MOK/加载/对拍仍未运行。
  当前仅基础信息、原始 MSR/MMIO/PCI 与 AMD PStates 只读子页，不将 CI 全绿宣称原平台全部功能恢复。
- 作者明确选择先恢复 AMD PStates 的可核实只读频率与原始值，暂无电压/电流定义。
  新增 gui/pstates.*，显式 CPUID 厂商/Family1Ah/硬件 P-state 能力门禁；按 PstateMaxVal 限制读取，
  配置频率与实时频率分开标注，禁用/保留编码/错误均不显示伪造零值；完整保留 64 位原始 MSR。
  GUI CPUID 封装在直接后端临时绑定并恢复工作线程 CPU 亲和性，模块后端保持原 HAL/ABI。
  无启动扫描、无写入、无 VID/电流猜测。新增五项 Qt 回归，预期合计 12 项结果，待云端实编验证。
  docs/amd-pstates.md 记录 Linux 固定提交、AMD PPR 页码/哈希、旧 ELF 函数地址和算法差异。
- 作者确认四套 CPU：Z790/i9-14900KS、W790 ACE/w5-2565X（18 核，明确纠正先前笔误）、
  W890E-SAGE SE/Xeon 658X、TRX50 SAGE/Threadripper PRO 9995WX；BIOS 均未知。
  写入 docs/platform-recovery.md 及独立 JSON，不把型号确认等同于 CPUID/拓扑/寄存器实测。
- 18c18c5 / run 36666985989：十个 kernel job 和九个 desktop job 成功；新 Qt SDK 从源码重建成功，
  GUI 最高 GLIBC_2.28、GLIBCXX_3.4.15、CXXABI_1.3.9，7 项 Qt 测试结果全部通过。
  EL10 在 fresh runtime 安装阶段发现仓库不提供 xwininfo；总门禁按设计失败。
  用独立 Xlib window-probe 替代 xwininfo/xprop，仍要求 IsViewable、实际 GUI PID 与窗口标题匹配，
  并加入错误 PID 的负向检查；辅助程序仅 CI 编译，不进入产品包。继续使用 Mutter/Xwayland，无 Xvfb 回退。
- 作者新增四组参考图：Z790 7 张、W790 ACE 2 张、W890E-SAGE SE 2 张、TRX50 SAGE 6 张。
  已全部逐图查看，2,173,180 字节原样纳入 docs/references/platforms，清单与 SHA 写入 docs/validation。
  记录 Intel Controls 电压域差异、AMD Per CCX OC/PStates 标签；不把样本值用作写入默认值。
  新增 ELF UI 字面量分析器，静态交叉核对 12 函数/1064 引用，补全 Frequency in MHz 等截断标签。
  截图不含 CPU 商品型号/BIOS，已具体补问；原 PStates 的 VID=306mv 只记为旧显示证据，未推导算法。
- 作者进一步选择继续恢复平台面板；已请求 CPU/主板/BIOS/优先面板，尚未收到具体信息。
  静态整理两平台共有的 23 个代表面板类及元对象槽，写入 docs/platform-recovery.md 和 JSON 证据。
  不从类名推出 CPU 支持范围、寄存器地址或单位；基础版构建验收继续独立推进。
- c63582b / run 36666155701：十个 kernel job 全部通过；Ubuntu24 的 fortified pread
  实际命中 1 次，transport 修复获得验证。EL8 GUI/测试程序链接、7 项 Qt 测试结果和 ABI 下限门禁通过。
  Ubuntu22/24、Debian12/13 的 native GUI、安装包与两个真实窗口冒烟通过。
- 同轮真实 GUI 矩阵发现四类差异：EL8/10 release payload 没有 DWARF，RPM debugsource 空清单失败，
  仅 GUI runtime spec 关闭自动 debug_package；EL9 curl-minimal 与 curl 冲突，按 /usr/bin/curl
  能力安装；Ubuntu20/Debian11 缺 wl_proxy_marshal_flags，qmake 明确限定平台插件为 xcb/offscreen，
  Wayland 桌面通过 Xwayland；Ubuntu26 xwfb-run 缺 xauth，显式加入两类 Xwayland runtime 依赖。
  bootstrap 配方改变会使 SDK 缓存/旧 seed 失效，下一轮真实重建 Qt，不能冒用旧配方的验证。
- 可见窗口冒烟增加四页截图，便于检查真实渲染。新增可复用 PE/ELF Qt 元对象静态分析器与输入
  SHA/清单证据；ELF 720 个 Qt 字符串表、Tool.exe 358 个，两者共有 243 个类名。
  分析器不还原 C++ 源码、不推断寄存器语义，不执行输入二进制。
- run 36665814220 实际完成 EL8 GUI 与测试程序链接，SDK seed/cache 校验成功；GUI 回归退出 1。
  首轮日志在失败时未打印测试文件，现用 finally 保留失败细节；修正模拟确认只调用 dialog.done
  而不点击按钮的问题，并清理误导缩进告警。未把这次链接成功当作窗口/功能验收成功。
- 新 transport 测试在 Ubuntu22/24/26 的 PCI 短读断言失败，其他七目标通过；补拦截有界缓冲区
  的 __pread_chk 并输出实际命中计数，等待下一轮验证 distro fortify 路径。
  从已生成 Qt SDK .prl 核实 zstd 和各 xcb 链接接口，补 Debian native GUI 开发包，EL8 Qt 配方不变。
- 新 SDK 缓存允许用已成功 run 36661824443 的精确归档哈希引导；实际比对当前两份构建配方
  与 bfa992d 完全相同。配方变化/旧 artifact 到期走源码构建，哈希错误失败；始终重编 GUI。
- 用户新提供 E:/Download/Edge/ 两个 ZIP；Windows 包 79,363,256 字节、158 项，SHA-256
  02a50088a94000f651f8783b32bf1ff63a48fd4e6a3909983c7c1ed0a5a417a3；Linux 包与此前相同。
  Windows 无工程/C++/.ui/PDB，Tool.exe 的 debug 项只有类型 13；静态读取 Qt 元对象确认
  rw_msr/rw_memory/rw_pci 和相应菜单入口。没有执行任何附带程序、驱动或 BIOS。
- 用户选择首批“基础信息、MSR/MMIO/PCI 原始读写，随后恢复平台面板”。新增 gui/ Qt5 qmake
  工程，复用 HAL/ABI；严格整数/宽度/范围验证、后台串行访问、具体目标写入确认及错误展示。
  启动无寄存器访问，写后不擅自回读，输入变化清空读结果。PCI 限于原后端支持的 0000 域/256 字节。
- 接入发现 HAL 真实设备传输把 CPU user_id 覆盖为 per-open token，旧 loopback 未覆盖该层。
  保留 CPU 命令目标编号，MMIO 仍回填旧令牌；模块对无效 CPU 返回 EINVAL，不回退到另一个 CPU。
  修复设备/MSR/PCI 短传输错误误报成功。ABI/HAL header 未变，HAL C 新哈希写入门禁和 docs。
- 新增 syscall-wrap transport 离线回归，以及真实 Qt 控件/请求编码测试；后者在每个目标 GUI
  编译后运行，失败停止打包。正常窗口冒烟仍要求无假设备的真实可见主窗口。
- 为 EL8 SDK 增加按 Qt/依赖脚本哈希的 Actions 缓存与 SHA-256 恢复校验，GUI 仍每次实编。
  首批新 GUI 沿用已有 HAL 的 GPLv2，未改变旧二进制/第三方许可；详细范围见 docs/gui-phase1.md。
  此提交尚待首次真实 GUI/打包/窗口矩阵，不预先标全绿。

### 仓库命名与多轮真实 Linux CI 验证

- bfa992d / Qt SDK run 36661824443 成功：EL8 GCC8.5/glibc2.28 实际完成 Qt5.15.18 静态
  构建、安装、AT-SPI 私有宏和 libqxcb.a 检查、SDK 归档与上传。下载后 tar SHA-256 为
  3aaa15077aa3c15989c6a0f7d40215d8210a1c6aa765d9e07590c16ca3823b55，与云端相同。
  压缩包内检查确认 Wayland 静态插件存在；qmake ELF 的 GLIBC2.28/GLIBCXX3.4.15/CXXABI1.3.8
  通过现有门禁。只证明 SDK 工具，不外推为 GUI 已链接/运行或 TLS 功能通过。
  新增 docs/qt-sdk.md、完整配置摘要和机器可读 run 证据；SDK 保存在 dist/qt-sdk/。
- 同一 bfa992d 的 portability run 36661823555 十个 kernel job 再次全绿。
  新摘要保存 job ID/结论；逐路径 git diff 确认模块、ABI/HAL、自测和打包源码与 3f7f942 相同，
  本地 dist/packages/ 保留第六轮已验证的十目标包并生成 SHA256SUMS，不冒充最新 artifact hash。
  baseline 仍缺实际 GUI，desktop 未运行，总门禁保持失败；没有把 SDK 成功计入 GUI 验收。
- 再次核对用户给定 Windows ZIP 路径，包括沙箱外查询，仍无此文件。
  文档纠正“路径待提供”为“路径已提供但文件不可读”，避免继续索要已丢失的 Linux 源码。
  源码交接包按 octool-2.0.1-src.tar.gz 重新生成，包含实际成功/失败证据与真机清单；
  它仍不是通过完整 GUI 发布门禁的发行版。
- 审阅 Qt 上游 top-level configure 和 qt_configure.prf，确认 AT-SPI 宏位于版本化 private header，
  改为扫描安装后 QtGui 头目录核验该私有 feature。
  对 summary 位于 qtbase/ 的推断在 run 36661368766 被实际早期检查否定；不能根据 configure
  的 cd 推断顶层 qmake 的 OUT_PWD。现按实际文件选择 config.summary 或 qtbase/config.summary，
  打印所选路径，缺失在 make 前明确失败。该次 atspi 探测已实际为 yes。
- EL8 Qt SDK 首轮 run 36659551087 确实进入 C++ 编译，官方 Qt 源 SHA 校验通过。
  实时 configure 日志显示 accessibility=yes 但 AT-SPI bridge 缺依赖而关闭。
  核对 Qt5.15.18 src/gui/configure.json 的 atspi-2 探测条件，补 libatspi2.0-dev /
  at-spi2-core-devel，并显式要求该 feature，安装后检查生成头的 bridge 宏。
  首轮日志保留为诊断，修复后重跑；诊断 runner 使用 JOBS=4，常规构建默认仍为 2。
  同一配置还显示 OpenSSL=no；原 GUI 网络功能缺源码无法确认，未把 SDK 声称为完整 GUI 验收。
- 第六轮 3f7f942 / run 36660297759：十目标完整 kernel job 全部通过，包含初装、同版本重装、
  卸载再安装；所有目标最终版本/vermagic 查询通过。回归确认每次安装刷新 depmod 修复有效。
  新证据写入 docs/validation/actions-run-36660297759.json；dist/packages/ 更新为这轮包。
  README、构建指南与云端指南同步当前状态，保留早期失败记录，GUI 总门禁依然失败。
- 第五轮 818af54 / run 36659952626 的生命周期测试找出 EL 三项和 Ubuntu26.04 重装缺模块索引问题。
  rpm_safe_upgrade 锁已生效；DKMS force rebuild 删除最后一个模块时清掉 modules.dep，
  随后 install 又跳过 depmod。将索引建立收敛到包内 dkms-register：每次安装后实际 depmod，
  按模块名核对版本/vermagic 再报告成功；移除 CI 只初始化一次索引的补丁。
  新的真实事务回归保留，继续验证完整卸载和重装。
- 新增 docs/gui-recovery.md，详细记录原源码丢失后的恢复/重构授权、Windows ZIP 仍不可读、
  历史二进制分析与本轮证据的区别、GUI 功能/硬件单位的待确认边界及恢复后的 CI 接入顺序。
- 第四轮 a8a5f1e / run 36659550123：十个目标 kernel job 全绿，共 11 个 release。
  真实 HAL/C 自测、17 项 Python 测试、Kbuild/modpost、临时证书签名、rpm/deb 构建和 DKMS
  installed/vermagic/version 查询均通过。已下载全部 artifacts，包复制到 dist/packages/。
  各镜像 digest、kernel release、包和 .ko 哈希写入 docs/validation/actions-run-36659550123.json。
  总门禁继续因 GUI 未恢复失败，不能写“完整矩阵全绿”。
- 将同版本包重装、卸载、再安装加入独立 kernel job，实际验证此前未测的 RPM safe-upgrade
  与 Debian prerm/configure，不再因 GUI 缺失而跳过模块包生命周期检查。
- 第三轮 e530b51 / run 36659298597：Debian11 和 Ubuntu20.04 kernel job 通过；
  其他目标 class_create 在 C 编译阶段通过，但 modpost 重读 Kbuild 时没有 try-run，触发误判。
  探测限定到 Makefile.build 的实际 C 编译阶段；clean/modpost 不执行探测。
  EL9 5.14 vendor 内核实际单参数，维持能力检测，不引入版本号分支。
- 用户给出的 Windows 包仍为 F:\OpenAI\Codex\project\octool\OCTool0528.zip；
  再次 Get-Item/目录枚举确认当前仍不存在。原 GUI 接口恢复还不能开始。
  新增手动 Qt SDK diagnostic 工作流，允许在恢复 GUI 期间独立验证 EL8 静态 Qt；
  与正常 baseline 共用构建函数，SDK 成功不计为 GUI 或完整矩阵成功。
- 用户确认原 Linux GUI 源码已丢失，授权先检查 Windows 版本，必要时重构 GUI；
  Windows 包的实际路径仍待提供。ABI/MMIO 保持兼容，未知硬件字段/单位仍不得推断。
- 第二轮 f2c494b / run 36658900518：Debian11 官方快照安装和离线测试通过；
  诊断日志确认 class_create 探测失败的直接原因是 GNU Make 将 `\#include` 反斜杠传入 C。
  改用独立 class_create_probe.c，随两条 DKMS staging 路径携带；不再用 Make 字符串生成 C。
  前轮添加的 flags 完整性保留，但不把它误记为已证实的直接根因。
- 第二轮 EL8 实编/签名/RPM 构建完成且 DKMS installed，但按名称 modinfo 失败。
  核实 DKMS 3.4.3 在没有 modules.dep 时跳过 depmod；headers-only 容器先初始化目标索引。
  EPEL dracut 钩子也不适用于没有启动映像的容器，仅在 bootstrap 禁用 post_transaction，
  不改发行包/用户 DKMS 设置；真机清单继续要求实际内核升级、签名和加载。
- 按用户后续要求，将公开仓库改名为 Instrumentum-Superfrequentationis，展示标题为
  Instrumentum Superfrequentationis；已核实 GitHub 新地址、公开状态并同步 origin。
- 首次提交 22d0ea0 的 Actions run 36657953069 实际完成：Ubuntu20.04 的 5.4.0-216-generic
  模块实编、C 离线自测、17 项 Python 测试、临时证书签名、deb 构建和 DKMS 安装通过。
  十目标总门禁失败；baseline 因缺原 GUI 源码失败，desktop 未执行，不将其豁免。
- EL8/9/10 离线测试通过，kernel-devel 安装后没有 /lib/modules/<release>/build，导致目标枚举为空。
  在一次性容器 bootstrap 中从 /usr/src/kernels 的配置读取 release 并补链接；
  校验已有链接目的地，禁止以宿主 uname 或推测版本代替目标头文件。
- Debian12/13、Ubuntu22.04/24.04/26.04 的 class_create 两种签名探测都失败。
  对照上游 Makefile.lib，补齐 parse-time 探测缺失的 compiler_types.h 强制包含与 module flags；
  保留每个签名的编译器 stderr，两种均失败时打印原始错误，避免仅看到通用失败。
  仍是编译能力探测，没有新增内核版本判断；实际修复结果由下一轮云端验证决定。
- Debian11 尚未进入编译：live security 索引引用的包返回 404。核实 Debian bug #1147093、
  archive.debian.org 尚无该 security Release；官方 20260831T235959Z 快照的签名索引和
  两个原来 404 的实际包均返回 200。仅在 Debian11 测试容器固定 main/security 快照；
  仅该历史源使用 check-valid-until=no，继续要求 APT 签名，不用 trusted=yes。
- bootstrap 日志从安装开始写入 artifact，安装失败也有完整证据。
  首轮结果与后续修复依据见 docs/actions-debugging.md、docs/verification-status.md。

### 公开 GitHub 仓库与实际 Actions 接入

- 用户明确授权创建公开仓库 Instrumentum Super-accelerandi，立即用 Actions 测试，
  后续开发完成再考虑转私密；仓库标识采用 Instrumentum-Super-accelerandi。
- GitHub CLI 与连接器均确认登录账号 SkyWalkerAMD；本源码目录作为仓库根。
- 现有十目标 workflow 使用标准 ubuntu-24.04 托管 runner；为 kernel/desktop job 增加
  简明目标名称，artifacts 设置 7 天保留期。GUI 缺失仍使 baseline/总门禁失败。
- 根 README 使用用户指定标题，程序/模块/协议/源码包名不改。新增 docs/github-actions.md，
  记录仓库路径、Actions 结构、计费依据和以后转私密的影响；历史 Cloud 限制不再阻挡 Actions。
- 扩充 Git 忽略规则排除旧 ZIP、环境文件和签名密钥；源目录检查未发现密钥或访问令牌。
- 实际 run、编译失败与修复结果在下方续记，不把首次推送准备当成验收通过。

### 输入与范围

- 从用户的 octool-linux-refactor.tar.gz 恢复源码，在原 port/、analysis/ 上扩展。
- 当前工作目录没有 GUI 源码；octool-linux.zip 是预编译产物；OCTool0528.zip 未找到。
- 遵守“不改 GUI 调用点/协议”：canonical ABI、HAL 源码保持逐字节不变，MMIO dispatch 未改。
- 新增根 docs/ 知识入口、多发行版指南、逐项真机验收清单、验证证据记录。
  历史指南里建议的 GUI 全 HAL 集成不作为本轮授权范围执行。

### 修复导入源码的构建与验证缺陷

- port/kmod/Makefile 的 all 规则原本只有 `$1`，不会构建模块；恢复显式 Kbuild 调用与 KDIR 支持。
- class_create 保持能力探测，不按 LINUX_VERSION_CODE 分支；从固定头文件排版 grep
  改为使用目标内核 include/flags 的一参数/二参数编译探测。原因是 vendor backport 与
  Debian 分离头文件布局；两种都失败时立即报错，避免错误工具链被判作旧 API。
  未发现并宣称新的 API 版本敏感点；新探测仍须在 Linux 实编验证。
- 删除 ABI 头的重复副本，模块包装头改为引用 ../abi，DKMS payload 保留两级目录。
- MODULE_VERSION 更新为 2.0.1；DKMS/source archive 版本取根 VERSION，使用点号。
- hwio_smoke 增加正式 Makefile 目标；模块后端缺失时失败，核数与 sysconf 对照。
- parity 拒绝空/截断 trace，没有稳定可读地址时返回 INCONCLUSIVE/2；
  selftest 加入 acceptance exit-code 判定。parity-run 不吞掉 GUI 崩溃/非零退出。
- tests Makefile 增加 ABI/header 依赖；clean 不再删除真实采集 corpus。

### 运行时与原生打包

- 新增 EL8 Qt5.15.18 静态 SDK 构建入口，锁官方源 SHA-256；保留 AT-SPI/D-Bus、xcb。
  Qt 自带 JPEG/PNG/zlib/PCRE/harfbuzz，关闭 ICU；默认 EL8 原生 GCC，避免新 GLIBCXX 需求。
- 新增原 GUI qmake shadow-build 接入 manifest。缺源码/许可证就失败，不生成占位 GUI。
- 新增可在 Windows/Linux 运行的 ELF 解析门禁，核对 GLIBC2.28/GLIBCXX3.4.25/CXXABI1.3.11，
  拒绝动态 Qt、ICU、libjpeg、OpenCV 和绝对构建路径依赖。
- 新增 xcb launcher、desktop 文件及实际窗口冒烟；EL10 使用 mutter+Xwayland，不能回退到 Xvfb。
  冒烟要求真实进程拥有可见主窗口并保持 5 秒，早退/超时均失败。
- 在原 packaging/ 中完成 DKMS 源码 staging、原生 RPM spec、deb control/hook 模板和统一构建器。
  原 Debian debhelper 模板不完整且 compat13 不适合所有目标，改由 dpkg-deb 与 dpkg-shlibdeps 构建。
- DKMS 安装不吞错误；枚举已安装内核头并检查 installed/vermagic；支持根据 CONFIG_GCC_VERSION
  选择 gcc-N，内核自动升级构建也重新选择。没有新增内核版本号判断。
- 提供旧 DKMS sign_tool helper；现代 DKMS 使用自己的 MOK 设置。包不覆盖全局密钥配置。
  CI 使用临时证书检查 sign-file；真实 MOK 登记/加载必须真机完成。
- udev 限定 octool_hwio 子系统及 mydev*、root:root 0600；不自动加载模块。

### CI 与源码交付

- 新增 targets.json 十目标矩阵，补入 Debian11/12/13，Ubuntu22.04 同时取 GA/HWE 头文件。
- kernel jobs 独立于 GUI：loopback、parity selftest、HAL、Kbuild/modpost、签名、DKMS 包安装。
- baseline 在 EL8 产出 SDK/GUI；desktop jobs 对每个目标本地重编 GUI、生成包，
  在新容器测试发行/native GUI、包卸载/重装。任一失败/跳过均阻止总 gate。
- 保存镜像 digest、包列表、kernel release、编译日志、modinfo、ABI 和窗口日志。
- 源码归档入口生成 octool-2.0.1-src.tar.gz 与 SHA-256；不使用下划线版本名，
  排除二进制、旧 ZIP 和私钥。完整发布归档要求 GUI preflight 通过。

### 首次本地验证与当时限制（后续 Actions 结果见本版本首节）

- 第一轮 Python 回归 9 通过、1 个需 Linux 编译产物的测试跳过；Python compileall 通过。
- Git Bash 对 10 个 shell 脚本、DKMS conf、launcher 的语法检查通过。
- Python3.8 语法、workflow YAML 结构、docs 链接、ABI/HAL 冻结校验、源归档两次生成一致性通过。
  源归档脚本执行位、名称及二进制/私钥排除策略已检查。
- 旧 octool ELF 实际被新 ABI 门禁拒绝：GLIBC2.35、GLIBCXX3.4.29、ICU70、libjpeg.so.8。
- GUI preflight 实际因缺 GUI 源码返回 2；没有跳过后宣称成功。
- 当前已连接 GitHub installations 中检索 octool 返回空仓库列表，未取得替代源码或 CI 入口。
- Windows 临时目录/Bash 管道沙箱问题经自动审批在沙箱外执行只读/临时文件测试解决。
- 未运行 Linux C 离线测试、Debian/EL/Ubuntu 模块实编、Qt 编译、rpm/deb 构建安装、
  云端 CI、GUI 窗口、MOK 或真实 MMIO 对拍。不能称“十目标全部完成”。
- 详细状态见 docs/verification-status.md，真机验收步骤见 docs/hardware-acceptance.md。

### 选择方案 2 后的云端入口和补充研究

- 当时误把用户“我选2”理解为提供已有 Linux 构建机；用户随后明确要求使用 OpenAI 托管云端。
  不能再把 SSH 信息作为用户待提供项；本次纠正与环境核实见下节。
  本地再次核对仍只有 octool-linux.zip 与重构树，没有 OCTool0528.zip/原 GUI 工程。
- 新增 port/ci/run-matrix.py，直接在 Linux Docker 宿主执行与 Actions 相同的容器内入口。
  全矩阵 31 阶段；支持 --plan、内核分项和目标子集。部分成功不会报告 full_matrix_passed。
- 每次运行生成独立源码快照并记录 SHA-256，各阶段独立源码副本；镜像 pull 后记录 inspect，
  后续按同一 image ID 启动。每目标保存日志、产物、退出码、状态和耗时；中断/超时保持失败。
  超时只停止本次唯一名称的容器，不清理用户其他容器或旧构建证据。
- 缺 GUI/baseline 失败不影响十项内核结果收集；desktop/runtime 的依赖失败明确标 blocked。
  requested_scope_passed 和 full_matrix_passed 分开；hardware_acceptance 始终为 not_run。
- bootstrap 增加容器标记、目标 ID/os-release/架构和 mode 校验，避免用错镜像。
  修复 process substitution 隐藏 Python 目标读取失败；kernel 模式只安装内核/打包依赖，
  与 Qt、X11、Wayland 开发依赖分离。Actions 与手工命令同步传容器标记。
- 修正 RPM 升级时仅最终卸载清 DKMS 的问题：add/remove 配对使用 --rpm_safe_upgrade。
  上游通过父进程识别 RPM 事务，add 保持在 RPM scriptlet 内直接调用。
  同版本已注册的 add 退出 3 需核实状态才接受；其他错误不吞掉。
  注册 helper 强制重建/安装，避免同版本新 release 留用旧对象；CI 增加 MODULE_VERSION 核对。
  原生升级/降级仍待 Linux 实测，当前不宣称已验证事务完整性。
- 实际读取 Qt 5.15.18 的 ImageFormats configure.json，确认系统 TIFF/WebP 的自动选择条件。
  新增 -qt-tiff -qt-webp，ELF 门禁拒绝 libtiff/libtiffxx/libwebp/libwebpdemux/libwebpmux；
  保留输入分析已记录的 TIFF/WebP 图像支持。上游链接/文本哈希和 DKMS 研究来源放 docs/cloud-build.md。
- GUI manifest 拒绝绝对路径和带 '..' 的输入，避免资源 staging 路径绕出私有目录。
- 源归档改为剪枝遍历 build/dist，避免扫描云端任务中重复的源码树；树内文件链接物化，
  云端只解压普通文件/目录并拒绝越界路径、链接和设备节点。版本/包名风格不变。
- 新增七项云端调度/归档回归：31 阶段计数、缺 GUI、单目标失败、runtime 失败、
  子集成功、截断进度不误报全绿，以及归档路径/链接拒绝和正常解压。
  Python 回归现为 16 通过、1 个 Linux-only 测试跳过；模拟调度不是实编证据。
- 最终 Python3.8 语法/compileall、ABI/HAL 冻结、docs 链接、重复源归档 hash、
  12 个 shell/conf/launcher 和两个 RPM scriptlet 的 Bash 语法、workflow 结构检查通过。
  实际 --plan 确认完整 31 阶段、Debian 子集 3 阶段；不存在的 target 按预期退出 2。
- docs/cloud-build.md 记录云机接入、Debian 内核先行、全矩阵命令、日志结构和总状态语义；
  docs/README.md、multi-distro.md、verification-status.md 与机器可读摘要同步。
- ABI、HAL 和 MMIO dispatch 未改变。Linux C 测试、十目标实编/包安装、GUI、MOK/对拍
  仍未运行；继续保留未完成状态，不能把本地静态检查称作十目标验收通过。

### 云端归属纠正与入口实测

- 用户明确“你用你的云端来测试”；撤回此前要求自有服务器/SSH 的错误前提。
  README、docs 知识入口、执行指南、验证状态和机器可读摘要同步更正。
- 再次实际检查执行工具：Node 代码工具返回 win32/x64，本地 shell 在 Windows F 盘。
  注册工具没有直接创建/附加 Linux 云沙箱的入口。
- 检查已安装 Codex CLI 的 cloud/exec/list 帮助，确认可向已有环境提交任务，要求 ENV_ID。
  只读 list 在沙箱内联网失败；自动审批后执行相同命令成功，返回空任务列表。
- 进一步实际打开 Cloud 环境选择器，加载完成后仅有全局筛选项，没有具体环境可选，
  随后退出。未提交云任务、未上传代码；不能从空列表推断所有工作区没有云环境。
- 依据已读取的 OpenAI 官方 Cloud 文档，记录正确路径是配置/选择托管项目环境。
  Docker 嵌套执行能力仍需实测，不把服务可连接当成已具备十目标构建环境。
- 新增 docs/cloud-access.md，保留 Linux runner 作为通用实现；源包重新生成以携带纠正记录。
  本轮只更正文档/验证元数据，Linux 模块、GUI、原生包和真机验收状态仍为未运行。

## 导入的历史日志（保留原文）

- [硬件访问层与 MMIO 对拍开发日志](port/CHANGELOG.md)
- [二进制与发行版移植分析日志](analysis/CHANGELOG.md)

历史验证范围只按原日志解释，不向本轮的 GUI、包或 Debian 内核结果外推。

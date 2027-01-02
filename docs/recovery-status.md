# 功能还原状态

## R16 物理机 Xeon w7-2595X + Pro WS W790-ACE 253 命令只读验收与 12 切片全链路修复（2027-01-02）

在 `v2.0.1-r15` 全部 6/6 GitHub Actions 工作流（`50/50` CI 任务绿灯、`47/47` 资产）发布并通过物理 AMD 9950X3D2 + ProArt X870E 8/8 实机复测（`dmesg` Δ = `0`）后，R16 首次在物理 **Intel Xeon w7-2595X（Sapphire Rapids-WS Refresh `06_8F` Stepping 8，26C/26T，26 核满载 `4800 MHz` / `553 W` VCore）+ ASUSTeK Pro WS W790-ACE（BIOS `2003`，64 GB Hynix DDR5-6400 RDIMM ECC，Rocky Linux 8.10 `4.18.0-553.el8_10`）** 完成 **253 命令严格只读 13 域全量验收**与桌面 GUI 冒烟（`dmesg` Δ = `0`，`10355 -> 10355`；`ldd` `68/68` 库零缺失、`--diagnose` `rc=0`、离屏 `0` 崩溃），并针对实机根因落地共享底座与 12 个并行切片全链路修复，详见 **[R16 物理机 Xeon w7-2595X + W790 验收与修复记录](r16-live-w790-spr-ws-fixes.md)**：

- **P0 总线/VRM/内存安全基座（PCH SMBus、`R8Vrm152c`/`R8Vrm1528`、EC Bank 4 双回绕与 RCD 零写修复）**：`R8MbSmbTransport::discover()` 动态发现 PCI `00:1f.4`（严格 class `0x0C05`）BAR4 I/O（W790 `8086:7aa3` 自动识别 `0x0780` 取代硬编码 `0xefa0`）与 BAR0 MMIO，并通过零构造 I/O 的 `ensureMbSmb()` 接入 D01/D04/D05/D06/D08/D10；修复 `checkVrm()` EC-SMBus opcode `0x0b` 2 字节块读识别 `[0x03, 0x8c]` -> `0x0f`，实现 Infineon `R8Vrm152c`（`0x05f0`, `0xbe`）与 `R8Vrm1528`（`0x05f8`, `0xbc`）Linear16/Linear11 遥测与控制方法（实机 `2136.72 mV / 258.5 A / 553 W / 51 °C / Vin 12.09 V / Iin 47.75 A / Pin 571 W`）、4 轨 W790 `vrmread-free` 自动布局及 `W790EcramWrapHint` 双 8-bit 回绕精确解包（`4 -> 260 A`, `42 -> 554 W`，`FaithfulElfReplay` 保留 BE16）；D10 `discoverDdr5RcdAddresses()` 安全模式改用只读 `probeAddress()` 并拒绝 `ec-smbus` 杜绝向在位 W790 CPU VRM（`0xBC`/`0xBE`）写入 `0x80=0x00`，新增只读 `readSprImcTopology()`（`fe:00.1` `8086:3251` `DIMMMTR`/`MCMTR` 1R/2R + ECC，不臆造 NDA 时序）、`dimm-flex` 双层守卫（消除伪 `147 °C`）与 CPU I3C BIOS SAI 锁定诊断。
- **P0/P1 路由修正、Intel 世代守卫与对称 AMD 专属守卫**：修复 `detectGnrSpR8()`（新增 `cpuidLeaf1Eax`）使 Xeon w7-2595X `launch-audit --live` 准确落入 `intel_ctl2` / `core_count: 26`；新增共享 `r8RequireIntelGen` / `r9RequireIntelLiveGen` 与 `r8RequireAmdCpu` / `r9RequireAmdLiveHost`，阻止 `z790-timings-adl`/`z790-adl-report` 在 W790 `0x09a2` 伪造 `rc=0`、将非匹配 Intel 世代命令（`nvl-status`、`gnr-vidtable`、`perfbias --family gnr-sp`、`{adl,arl,gnr,nvl}-xoc`、`{adl,arl,nvl}-mb`）及 Intel 宿主机上的 AMD 专属实时路径（D06 `r9-amd-oc` 含修复 `detect ccx_count: 0`、D01 `r9-gpt-mb`/`r9-am5-tuners`/`r9-tr5-vrm0/1`/`dram-rgb --bus amd`、D04 `vrmread-am5`/`vrmzenith`/`dyn-edc`/`--strix-halo`、D05 `sbrmi`）统一以 `-ENODEV`（0 硬件操作）拦截；`w790-refresh` 优雅兼容缺失 `0xc4`（`MC_VCCD` `"N/A"`）。
- **P1/P2 Intel 实时遥测、协议、RAS 与遗留 `06_8F` 只读解锁**：D08 `pm0` 补齐 `MSR 0x606`（`ESU=14`, `61.035 uJ/LSB`）+ 真实 `dtSec` + CLI `--interval-ms 200` 与 GUI `0.00006104` 修正（恢复实机 `~475 W` RAPL 功耗）；D09 `oc-gate` 新增 `S05IntelGen::SprHedt` 走 `OCMB 0x01`/`MSR 0x194`、`vf-read` 诚实返回 `-ENOTSUP` 并附带 `domain_target`（`48x @ 1148 mV`）；D11 `pf-monitor --live-msr` 移除假占位 VRM（`1250 mV / 150 W / 50 °C`）并新增 opt-in `--probe-vrm`；D05 `peci` 补齐忙位轮询与 `CC`/`FCS`/`0x0000` 校验（解锁实机 `58.3 °C` & SPR Rev 4.1 DIB）、`fivr` 前置 Bank-3 `0xFFFF` 检查零篡改 `EC[1, 0x37]`；D01 Force Sensor / Mount Compass 补齐 `0xFFFF`/`0xFF` 哨兵与 `dmiBoardName` 门禁；D03 新增 `biosmb-read/write --spr`（PCU CR1 `8086:3259` `0x8C`/`0x90` 自动发现）；D02 `r9-whea-monitor` 落地 EDAC sysfs + 有界非阻塞 `/dev/kmsg` APEI/GHES/EDAC RAS 解析器（捕获 EL8 `skx_edac` `0 CE` 纠错事件）；遗留 `intel-oc-read`/`intel-turbo-read`/`intel-energy-read` 增补 `06_8F` 只读解锁（`editable: false`，全部写路径维持 `06_B7` 锁定）。
- **验证边界**：`port/abi/*`、`port/hal/*`、`port/kmod/*` 与 `cli/commands.cpp::parse()`（`--emit == 1780`）100% 零改动；本地静态 Clang 全部受影响核心/CLI 套件、11 领域切片 105/105 专项变异验证（另含 Wave 1B 遗留 `06_8F` 切片校验）、Linux `x86_64`（对接 EL8 Qt 5.12 头文件）与 macOS `aarch64` `zig c++` 严格交叉编译及 `port/ci/validate-local.py` 均通过；Linux 原生 Qt5 GUI 实跑、`cli/test_process.py` / `cli/test_r7_platforms.py`、ASan/UBSan + `cppcheck`、11 发行版打包矩阵及 `v2.0.1-r16` 实机复测均为**未运行，等 CI**。

## R15 满载 9950X3D2 88 命令验收、VRM/DMI/PF 实证修复、全域 Intel 实时安全守卫与 GUI ↔ CLI 1:1 收口（2027-01-02）

在 `v2.0.1-r14` 全部 6/6 GitHub Actions 工作流（49/49 CI + `release.yml`）全绿发布并在物理 **AMD Ryzen 9 9950X3D2（Granite Ridge 双 3D V-Cache `1Ah/44h`，`192 MiB L3`）+ ASUS ProArt X870E-CREATOR WIFI（BIOS `2604`，Rocky Linux 8.10 `4.18.0-553.el8_10`）** 16 核 `stress` 满载（~`242 W` PPT）下完成 **88 命令纯只读验收与 13 域全量扫描**（`dmesg` Δ = `0`，`1334 -> 1334`，0 P0 故障；验证 EL8 桌面 GUI RPM 22 张离屏 PNG、Zen 5 SVI3 `1270`/`850 mV`、只读 `amd-smu-read 1|2|5` 与写门禁、`0x00620205` `242 W` `0.01 W` 吻合）后，R15 完成了 7 条根因实证与 Core + CLI + GUI 全链路修复，详见 **[R15 物理机满载验收、VRM 修复、安全守卫与 1:1 收口记录](r15-live-9950x3d2-vrm-guards-parity.md)** 与 **[Granite Ridge PM 文档（R15 附录）](amd-granite-pm.md)**：

- **D04 VRM 遥测与探测全闭环（ASP2206 `MP2857`、EC Bank 4 模解包与 `vrmread-free`）**：3 轮只读实测证实 ProArt X870E 的 ASP2206（`0x99=0x02`, `0x9a=0x2857`）真实估算输入遥测位于 Page 0 `0x8e`（`0xe8a3 -> 20.375 A`）与 `0x93`（`0x181f -> 248.0 W` vs `228 W` 输出 = `91.9%` 效率），`R8Vrm2206` 在 `SafeHardwareWrite` 下按 Linear11 优先读 `0x8e`/`0x93` 并仅在缺失/全零/全一时回退 `0x89`/`0x97`（`FaithfulElfReplay` 不动，`setLoopOrPage(>1)` 返回 `-EINVAL`）；逐比特实证 10 组快照确认 ProArt X870E EC Bank 4 `vrmread-ecram` 存在 `m<<3` 与 8-bit 截断两阶段固件缺陷（Rail 0 每 `64 W` / Rail 1 每 `16 W` 回绕），落地 `V*(I+0.5)` 消歧 + `1.5 W` 未来 BIOS 守卫的 `±0.00 W` 精确模解包（`ASP2206-ECRAM-POUT-WRAP`，`FaithfulElfReplay` 保留原始 BE16）；`vrmread-free` 默认改为 `"auto"` 并接入 `checkVrm()` 自动探测及 `-ENODEV` 未命中守卫（CLI + GUI，0 盲探 `0x40`）。
- **`vclamp` / `vclamp-monitor` AMD 自动识别、有界 Linux DMI 读取与跨厂商 `pf-monitor --live-msr`（D04 & D11）**：`vclamp` 与 `vclamp-monitor` 补齐 PCI `0:0:0` 自动 AMD 识别（CLI + GUI，离线 `--capture` 零触碰）与 `gui/platform/linux_r9_devices.{h,cpp}` 有界 `readLinuxDmiBoardName()` 自动填充 `board_product`；`pf-monitor --live-msr` 在 `r84_s07_ui_util` 实现跨厂商分派，AMD Zen 1–5 走 `MSR 0xC0010293` + 只读 PCI `0:0:0` `0xE0/0xE4` NBIO SMN `0x00059800` Tctl + 共享有界 `readLinuxK10TempC()` 回退（EL8 `4.18` 无 `k10temp` 亦可直接工作，零触碰 Intel `0x19C`/`0x198`）。
- **全域跨厂商 `GenuineIntel` 实时安全守卫（D01/D03/D04/D05/D07/D08/D09/D10/D11/D12）**：新增共享 `r8RequireIntelCpu` / `r9RequireIntelLiveHost` 守卫（CPUID leaf 0），覆盖 10 个域的 Core + CLI + GUI 实时入口并在 AMD 主机以 `-ENODEV`（0 硬件访问、GUI 零构造 I/O）拦截，消除 **P0 `perfbias` 写 AMD `MSR 0x48`（`IA32_SPEC_CTRL`）跨厂商隐患**、`hgs` `-EIO` 及 **`oc-gate` 默认 `nvl` 静默假阳性 `rc=0`**，同时保留 `arc-oc`、`r9-arc-monitor`、`launch-audit`、D03 原始原语及全部离线路径。
- **R11–R14 GUI ↔ CLI 1:1 差异收口与 Granite 实机标定 PM / PBO 对齐**：修复 D06 P0 `writePercoreCppcLive()` 选择性 `has*` 与 `Use Target MHz -> MaxPerf` 缺陷、GUI 实时多窗口增量 `clkstretch`、CLI+GUI `tr5-fallback` AMD FCH-SMB 路由及 `Detect` 拓扑/双 X3D/`--zen5`/`Flush X3D Cache`；D10 补齐 CLI+GUI EXPO 1.1 逐档案明细、GUI 多 DIMM `pmic-read --addr auto`、`Memtime` Bank/刷新槽选择器与 `UmcPanel` `0xFFFFFFFF` `"Unmapped"` 标签；D04 补齐 `asusvrm` 自动识别/`checkVrm()`、`--mode safe|replay` 与 Fan `Read All 7 Channels`；D05 `nct-sio` 补全 `/14E8` 与 `amd_quirk` 行并更新 `gui/main.cpp` 简介；Granite Ridge `0x00620205` 新增 `granite_live_calibrated` 11 字并行视图（`pmView` 索引 17，既有 `fields[0..55]` 与 `41/19/241` 不动，`W27..W38`/`W265` 因满载超过 `5.650 GHz` 保持未映射）、Core Row 1 `voltage_model`/`measured_voltage` 告警、`amd-pbo` `0x00625700` 增发读写版本数组及 `AmdTuningPanel` G1/G2 门控。
- **验证边界**：`port/abi/*`、`port/hal/*`、`port/kmod/*` 及 `cli/commands.cpp::parse()`（`--emit == 1780`）100% 零改动；本地静态 Clang 全部受影响核心/CLI 套件、60/60 专项变异验证、Linux x86_64 `zig c++` 严格交叉编译（对接 EL8 Qt 5.12 头文件）、`check-r7-coverage.py --check` 与 `port/ci/validate-local.py` 均通过；Linux 原生 Qt5 GUI 实跑、`cli/test_process.py` / `cli/test_r7_platforms.py`、ASan/UBSan + `cppcheck`、11 发行版打包矩阵及 `v2.0.1-r15` 实机复测均为**未运行，等 CI**。

## R14 物理机 9950X3D2 桌面 GUI 验收、PM 表交叉标定、安全可逆写入验证与收口修复（2027-01-02）

在 `v2.0.1-r13` 于 **物理 AMD Ryzen 9 9950X3D2（Granite Ridge 双 3D V-Cache `1Ah/44h`，`96 MiB × 2 = 192 MiB L3`）+ ASUS ProArt X870E-CREATOR WIFI（BIOS `2604`，Rocky Linux 8.10 `4.18.0-553.el8_10`）** 实机验证闭环后，R14 完成了桌面 GUI 安装渲染验收、Granite Ridge `0x00620205` 三状态 PM 表物理交叉标定、`W1–W5` 严格安全可逆写入验证（全程 `dmesg` 增量 = `0`）以及四项代码与 CI 收口修复，详见 **[R14 物理机 9950X3D2 桌面 GUI 验收、PM 标定与收口记录](r14-live-9950x3d2-gui-writes-polish.md)** 与 **[Granite Ridge PM 文档（2027-01-02 实机标定附录）](amd-granite-pm.md)**：

- **桌面 GUI 实机验收（PASS）**：`octool-2.0.1-1.el8.x86_64.rpm` 校验与安装通过、`ldd` `0` 缺失库、Polkit 策略就位、`--diagnose` 返回 `0`；`QT_QPA_PLATFORM=offscreen` + `OCTOOL_SMOKE_SCREENSHOT` 完整产出 **22 张实机 PNG 截图**（覆盖全部 11 个顶层标签页 + 10 个 Intel 子页 + AMD PM 子页），视觉核验清晰且启动期零硬件访问，`dmesg` 增量 = `0`。
- **Granite Ridge `0x00620205` 三状态 PM 表交叉标定（PASS）**：通过 `Idle` / `1C (CPU 0)` / `4C (CPUs 0,1,8,9)` 同步采集与 `ASP2206`/`nct-sio`/`MSR 0xC0010293`/`amd-pbo-fmax-read` 交叉印证，标定 `W20..W26` 功耗块（`W20..W22` 逐比特等于 `SVI ch0..2`、`W26` Socket PPT `80.45 -> 90.84 -> 100.31 W`）、`W113..W115`/`W125..W127`（FCLK/UCLK/MCLK）、`W27..W38`（`5.650 GHz` Fmax）与 `W265`（`5.500 GHz` 手动 OC）、1:1 OS CPU -> PM Core 槽位映射（`CCD0 = 0..7`、`CCD1 = 8..15`）、Core Row 0/2/4/12、Core Row 1 `1.60..2.04` 非实测伏特确认及 CCD Row 0/1/2/3/4/6/8（静态解码器元数据与写保护标志不变）。
- **安全可逆写-回读-恢复验证（`W1–W5` 全通，`dmesg` Δ = `0`）**：空闲风扇 `ch0 CHA_FAN1P`（`0 RPM`，`ch6 W_PUMP+2` 未触碰）、ENE Aura DRAM RGB `0xe2`/`0xe6`、CPU 15 Per-Core CPPC `171 -> 170 -> 171`、进程亲和性 `0,8 -> 0-15` 及 SMU `0x00625700` 双层写门禁硬拦截（`-22` / `-95 -ENOTSUP`、`write_attempted: false`）全部 PASS。
- **R14 四项收口代码与门禁修复**：解锁 AMD EXPO 1.1（`0x11`）解码（`spd_core_test` 62 组、`r84_s06_core_test` 752 断言，负向门控迁至 `0x12`）；启用 Zen 5 `1Ah/44h` P-state 9-bit SVI3 电压解码（`245 + 5*vid mV`、`1270`/`1290`/`850 mV`，`pstates_core_test` 19 组）与只读 `amd-smu-read --profile granite-ridge --message 1|2|5`（`amd-smu-send` 保持关闭，`amd_granite_controls_core_test` 14 组）；引入 `PercoreCppcState` 显式 `has*` 掩码根治 W3 预检发现的 `!= 0u` 无法清零与 `maxPerf` 误清零缺陷并同步 `port/tests/test_*.py` 场景组计数断言。
- **验证边界**：`port/abi/*`、`port/hal/*`、`port/kmod/*` 零改动；本地静态 Clang、变异验证、Zig Linux x86_64 交叉编译、`port/ci/validate-local.py` 与 `check-r7-coverage.py --check` 均通过；Linux 原生 `cli_test` / `cli/test_process.py`、Qt5 GUI 测试、11 发行版打包矩阵及 `v2.0.1-r14` 实机复测均为**未运行，等 CI**。

## R13 物理机 9950X3D2 + X870E 实测诊断与六主线闭环修复（2027-01-02）

在 `v2.0.1-r12` 于 **物理 AMD Ryzen 9 9950X3D2（Granite Ridge 双 3D V-Cache `1Ah/44h`，96 MiB × 2 = 192 MiB L3）+ ASUS ProArt X870E-CREATOR WIFI（BIOS 2604，Rocky Linux 8.10 `4.18.0-553.el8_10`）** 纯只读实测验证 R12 `amd-pm-native-read` 双路径（`octool_hwio` + 直连 `/dev/mem`）`2452 B` `0x620205` 全通、Richtek PMIC `Vin=5040 mV / SWA/SWB=1455 mV / SWC=1800 mV` ADC 稳定延迟全通及双 3D V-Cache `192 MiB L3` 验真后，R13 结合实机发现与原版 ELF 深度审计完成了 6 条独立主线修复，详见 **[R13 物理机 9950X3D2 + X870E 实测诊断与六主线修复记录](r13-live-9950x3d2-fixes.md)**：

- **P0 内核 MMIO 物理地址位宽守卫与 AMD UMC Memtime**：`port/kmod/octool_hwio.c::mmio_map_bounds()` 新增 `#ifdef CONFIG_X86` `x86_phys_bits` 越界 `-ERANGE` 拦截（彻底消除 `0x0080000000013000` 触发 `__ioremap_caller` WARNING；`mmio_write()` 严格仅 `ioremap()`，`port/abi/*` 与 `port/hal/*` SHA-256 未变）并移除 `dkms.conf` 废弃 `CLEAN=`；`r84_s06_ddr5_mem` 拒绝非 Intel 主机读取 MCHBAR（`-ENODEV`、零 MMIO/PCI `0x48` 访问）；`amd_umc` 新增实机 `0xFFFFFFFF` 未映射寄存器守卫与 ELF 对齐的 `readAmdUmcMemtime()` 自动扫描解码，D10 CLI/GUI 同步补齐 AMD UMC Memtime 与 SPD/PMIC/PMIC Raw `--addr auto` / Discover 对齐。
- **P1 Granite Ridge SMU `98.87.0` 只读 PBO 解锁与 ASP2206 VSOC 修复**：`amd_pbo` 仅对 4 条只读命令（`capabilities`/`fmax-read`/`scalar-read`/`curve-shaper-read`）放行 `0x00625700`（全部 6 条 Granite 写路径继续严格钉死 `0x00625400`、`98.87.0` 立即 `-ENOTSUP`，诚实标志位不变），`amd-smu-probe` 新增只读 `--profile granite-ridge`；`R8Vrm2206` 安全模式修复 Page 1 `0x1800` 高位 `0.5 W/LSB` 缩放（实机 `0x1821` `264 W -> 16.5 W`，`FaithfulElfReplay` 保留原版行为），留证 X870E `vrmread-ecram` Bank 4 原始 BE16 行为，`asusvrm` 自动识别 `is_amd`，D04 GUI VRM Monitor 首次轮询自动 `checkVrm()`。
- **P0 `biosSmuCmd` 邮箱修复、Zen 5 / 9950X3D2 D06 全量加固与 AM5 总线 D01/D05 对齐**：修正 `R8LiveAmdSmuTransport::biosSmuCmd` 邮箱至原版 ELF 地址（`0x03b10530/57c/9c4`、Shimada `0x03b10930/97c/9c4`）；补齐 Zen 5 9-bit SVI3 VID（`0..511` + bit 32）、CPUID `0x8000001D` 双 3D V-Cache `192 MiB L3` 识别与 256 MiB 刷缓存上限、2-CCD `bycore`、连续增量 `APERF`/`MPERF` `clkstretch`、AM5 `cpufunctions` SMBus 及 D06 GUI `probePlatformLive()` / `isZen5` 对齐；`r9-dram-rgb` 与 `r9-board-eng pchsmb` 接入 AM5 `i2c-dev -> ensureAmdFchSmb` 自动路由（零触碰 Intel `0xefa0`），`nct-sio` 按原版 ELF 自动启用 `1022:14b5`/`14d8`/`14e8` AMD quirk（CLI + GUI 1:1）。
- **验证边界**：本地静态 Clang 23.1.7 全部受影响核心与 CLI 单测、17/17 专项变异验证（22/22 目标运行全击杀）、`validate-local.py`、`test_portability.py`（11/11）与 `check-r7-coverage.py --check` 全部通过；Linux 原生 `kmod_stub_test` / Kbuild / DKMS、Qt5 GUI 测试、11 发行版打包及 `v2.0.1-r13` 9950X3D2 实机复测均为**未运行，等 CI**。

## R12 物理机复测闭环修复（WB 保留内存 PM 读取、ASP2206 安全对齐、PMIC ADC 稳定延迟与 `--addr auto`，2026-12-29）

在 `v2.0.1-r11` 于物理 **ASUS ProArt X870E-CREATOR WIFI（BIOS 2604）+ AMD Ryzen 9 9950X（`1Ah/44h`，Ubuntu 24.04）** 实测取得 7/10 一次全通并读出实机 DDR5 SPD（`0xA2`/`0xA6`）与 Richtek PMIC（`0x92`/`0x96`）后，R12 针对剩余实机根因完成了 4 项修复，详见 **[R12 X870E + 9950X 复测实机修复记录](r12-live-x870e-followup-fixes.md)**：

- **Granite Ridge PM 表 WB 保留内存双路径只读修复**：`port/kmod/octool_hwio.c::mmio_read()` 在 Linux `>= 4.3.0` 上新增 `ioremap()` 失败后的只读 `memremap(MEMREMAP_WB)` 回退（`mmio_write()` 严格仅允许 `ioremap()`）；`gui/platform/linux_hwio.cpp` 在 `HWIO_BE_DIRECT` 只读返回 `-EAGAIN`/`-EINVAL` 时回退无 `O_SYNC` 只读 `/dev/mem`，彻底消除 `x86/PAT` 冲突；`port/abi/*` 与 `port/hal/*` SHA-256 锁定完全未动。
- **ASP2206 安全模式物理对齐与 ELF 回放双轨**：`R8Vrm2206` 在 `SafeHardwareWrite` 下将 VSOC Page 1 无指数 `0x96` 解码为 `/16` W（`224 -> 14.0 W`）并使 `getIin()`/`getPin()` 读取标准 PMBus `0x89`/`0x97` Linear11（不再误读 `0x8e` 温度寄存器），同时 `FaithfulElfReplay` 保持原版 ELF 100% 一致。
- **DDR5 PMIC ADC 稳定延迟与 `--addr auto` 自动扫描**：`readPmicTelemetry()` 新增 `adcSettleMs` 稳定等待参数，D10 CLI/GUI 实机路径统一传 `5 ms`（首通道 `10 ms`），修复 Richtek PMIC5000 6 轨电压错位 1 格；`spd-read`/`pmic-read` 新增 `--addr auto` 自动扫描 `0xA0..0xAE` / `0x90..0x9E` 并输出 `detected_addrs`（AMD EXPO 1.1 `0x11` 受既有 R3/R4 钉死测试约束暂保留原状）。

## R11 首次物理机（X870E + Ryzen 9 9950X）只读验证与 8 项实机修复（2026-12-29）

在 `v2.0.1-r10` 于物理 **ASUS ProArt X870E-CREATOR WIFI（BIOS 2604）+ AMD Ryzen 9 9950X（`1Ah/44h`, Ubuntu 24.04 `6.8.0-31-generic`）** 首次完成 DKMS 编译签名加载（`/dev/mydev`）与全模块只读实测后，R11 针对实机暴露的 8 项差异完成了 ELF 对照与全链路修复，详见 **[R11 X870E + 9950X 实机诊断与修复记录](r11-live-x870e-hardware-fixes.md)**：

- **VRM2206（ASP2206 @ `0x86`）与 AMD FCH-SMB 通道**：新增 `R8Vrm2206`（`0x0e`/`0x089e`，双轨 VCore/VSOC + Page 0 `READ_POUT` 2 W/LSB）、`R8AmdFchSmbTransport`（`RW_MMIO_AMD` `0xFED80300` -> `0x0B00`/`0x0B20`）与零构造 I/O 的 `ensureAmdFchSmb()`，并增强 Linux `/dev/i2c-*` `SMBus PIIX4` 自动优选，彻底消除 D04 `vrmread`/`vrmread-am5` 与 D10 DDR5（`spd-read`/`pmic-read`）在 AMD 主板上误触 Intel `0xefa0` 导致的 `-EIO`/`-EBUSY`（GUI 控件与 CLI 保持 1:1 对齐）。
- **Zen 5 识别与 12-bit FID 修复**：`detectAmdPlatformContext()` 结合 CPUID `Family 0x1A` 区分 Granite Ridge 与 Raphael、读取品牌串与真实物理核数（含 SMT 关闭 16P/16L）；`percore-cppc`、`amdvf`、`clkstretch` 对 Zen 5 启用 `(raw & 0xFFF) * 5 MHz` 解码（修正 `5400 MHz` 错算为 `2800 MHz`）。
- **SMU `98.87.0` 只读 PM 探测、EC-SMBus NACK 与文档收口**：`amd_pm_native.cpp` 只读路径支持 BIOS `2604` SMU `0x00625700` 进入严格 PM 表版本与长度核验（所有写路径和 `same_boot_verified=false`/`mp5_commit_verified=false`/`runtime_write_enabled=false` 不变）；`pollEcSmbReady()` 拦截 NACK `0x90` 返回 `-ENXIO`；`whea_monitor` 改为数值排序；修复 `README.md` 3 处过时快速上手命令；`port/abi/*`、`port/hal/*`、`port/kmod/*` 零改动。

## R10 深度 REA、235 函数 Ghidra 闭环、4,764 向量锁步与真 Qt5 CI（2026-12-26）

R10 在 R9 13 域全量对齐与 `v2.0.1-r9` 预发布基础上，完成六条深度离线逆向与质量工程主线，详见 **[R10 深度 REA、真 Qt5 CI 与锁步验证总览](r10-deep-rea-verification.md)**：

- **真 Linux Qt5 GUI 测试双矩阵 CI**：新增 `gui/tests/r9_gui_tests.pro`、`gui/tests/r9/d01..d13/dXX.pro`、`port/ci/run-r9-gui-tests.sh` 与 `.github/workflows/r9-gui-tests.yml`（Ubuntu 24.04 Qt 5.15 + Ubuntu 20.04 Qt 5.12.8 容器无头运行全量 13 域 GUI 测试）；补齐 `R9SimpleCurveWidget` `Q_OBJECT` 宏及全量 29 处 `QFileDialog` 静默门禁。
- **235 函数 Ghidra 12.1.4 深度审计闭环**：[`analysis/tools/audit-r10-ghidra-corpus.py`](../analysis/tools/audit-r10-ghidra-corpus.py) 对全部 18 项云端 Ghidra 研究（235/235 函数、148,322 行反编译 C 代码）完成复核，**19/19 重点差异全部 `FIXED`（`OPEN=0`）**，6/6 安全红线不变；覆盖 D00–D13 全部关键协议、V/F 公式、AMD SVI3/SMU、Intel OCMB/ARL/NVL/GNR、DDR5、HEDT 与 I3C 修复。
- **4,764 向量原版 ELF ↔ 重构 C++ Unicorn 锁步零意外差异**：4 套锁步套件（`diff-r10-elf-vs-cpp.py`、`diff-r10-lockstep-board.py`、`diff-r10-lockstep-cpu.py`、`diff-r10-lockstep-mem-i3c.py`）对实机样本 `75c193b7` 实跑 **4,764** 组向量，取得 **4,612 比特精确 + 152 记录在案的安全/策略加固、0 意外差异**。
- **三份 `.ko` 指令级 REA 与双固件深挖**：`rea-r10-kmod-{0,1,2}.py` 实证加固版 `octool_hwio.ko` 21/21 加固检查全通；`firmware-granite-opaque17.py` 将 X870E 无名 PM 字解析推进至 **235/241（97.5%）**、总体 **288/301（95.7%）** 及 MP5 **30/30（100%）**；`firmware-wrx90-banks456.py` 解出 WRX90E BIOS 1405 Banks 4/5/6 **103/103** 远跳板并新增 `.github/workflows/rea-wrx90-8051-study.yml` 云端 8051 反编译流水线。
- **解析器模糊测试、静态分析 CI 与自动发版**：新增 `r10_parser_fuzz_{a,b}_test.cpp`（20,390+ 向量，接入 `gui/core/r9_core_tests.cmake`）、`.github/workflows/r10-static-fuzz.yml`（`cppcheck` + ASan/UBSan + 16 项 Python `--selftest`）与 `.github/workflows/release.yml`（11 发行版一键发版与 5 层私密草稿保护）；物理主板实机读写验证及 H01 `FlashEC` `-EPERM` / X870E 诚实标志位边界继续保持不变。

## R9 全量 GUI ↔ CLI 1:1 对齐、实时硬件接线与 Deep REA 总集成（2026-12-26）

R9（Wave 0–Wave 3）在 R8 共享核心与 44/44 云端 CI 绿灯基础上，完成了全部 **13 个域（`D01`–`D13`）、27 项 GUI ↔ CLI 1:1 映射目录、实时 Linux 硬件与 OS 设备惰性传输层、原版风格顶栏 `QMenuBar` 路由以及 35 项 Unicorn/Capstone 实证 ELF 差异修复**，详见 **[R9 GUI ↔ CLI 对齐与 Deep REA 总览](r9-gui-cli-parity.md)**：

- **27 项 GUI ↔ CLI 权威目录与门禁**：[`gui/core/r9_parity_catalog.{h,cpp}`](../gui/core/r9_parity_catalog.cpp) 锁定全部 13 域 27 项（`r9-parity` 离线只读查询）；`cli/r8_commands.cpp`、`cli/r9_cli.cmake` 与 `cli/CMakeLists.txt` 完整接通 `cli/r9_d01_cmd.cpp`–`cli/r9_d13_cmd.cpp` 全部 27 条新命令与 `--help`（0 工厂调用），新增 `cli/tests/r9_parity_gate_test.cpp` 与 13 项域级 CLI 单测，并保持既有 71 条 `cli/commands.cpp::parse()` 命令与 `check-r7-coverage.py --check` 100% 不动。
- **Qt5 GUI 全量挂载与零启动 I/O 保证**：`gui/r8_panels_mount.{h,cpp}` 严格保留既有 Tab `0`–`8` 索引不动，Tab `9`（`R8 Live Panels`）挂载 `D01`（9 面板）+ `D02`（4 面板），Tab `10`（`R9 Full Suite`）挂载 `D03`–`D13`（14 面板），覆盖 27/27 `guiObjectName`；`gui/r9_mainwindow_menus.{h,cpp}` 安装原版 5 组顶栏菜单（`Board Functions`、`CPU`、`Intel`、`DB Query`、`Others`）；`gui/r9_gui.pri` 完整注册全部 13 组 R9 控件与菜单路由（纯 `QtCore`/`QtGui`/`QtWidgets`、Qt 5.12 安全 API、0 构造硬件 I/O、0 启动活动定时器）；`gui/tests/regression.cpp` 增量新增 `r9MountedWindowParityAndMenus()` 挂载与菜单回归。
- **实时硬件与 Linux OS 设备惰性层**：`gui/core/r9_live_transport.{h,cpp}` 与 `gui/platform/linux_r9_devices.{h,cpp}` 提供零构造系统调用的 MSR/MMIO/PCI/IO/EC、`/dev/i2c-*`、POSIX `termios` 串口/Cryo/I3C UART、`/sys` MCE/EDAC、`dlopen("libigcl.so")` + Intel DRM `hwmon` 及 `sched_setaffinity` 适配；`r9-flashec` / `R9D05FlashEcPanel` 维持 H01 实机刷写永久 `-EPERM` 硬拦截。
- **Deep REA 与 35 项 ELF 实证修复**：通过 `analysis/tools/replay-r9-board-vrm.py`、`replay-r9-cpu-mem.py`、`replay-r9-delta46-i3c.py` 实跑原版 ELF x86_64 指令并修复 D01–D13 35 项核心协议/位域/缩放/时序差异（另去除 `gui/r8_unported_panels_widget.cpp:857` 重复 `.lighter(108)`、消除 `gui/r8_unported_panels_widget.cpp:877` vexing-parse 并隔离 `gui/core/r8_amd_gaps.h:435` 的 Qt `slots` 宏冲突）；新增 18 项双 ELF Ghidra 12.1.4 研究表（`r9_rea_studies.py`：`44598dc8` 233 函数 / `75c193b7` 235 函数，含 46/46 语义变更回调）、X870E Granite PM 301/301 流水线分解（276/301 静态生产者已追出，0 臆造物理单位）与 WRX90E 1405 8051 五 Bank 深度分析器。
- **本地多工具链已验收 / 待云端 CI 与物理硬件边界**：本地已通过 MSVC 19.44 Release（`/W4 /WX`）**136/136**、静态 Clang 23.1.7（`-static`）**136/136**（`bad_dynamic=0`）+ **14/14** R9 CLI 测试、`zig c++` Linux x86_64 glibc 2.28 **37/37** CLI/OS 单元与 **17/17** 严格 Qt 5.12 桩 GUI 单元、以及 **13/13** 仓库与 REA 门禁脚本；真机 Qt `gui-regression` 运行、11 发行版打包矩阵及云端 Ghidra 12.1.4 研究为**未运行，等 CI**；实板硬件读写与物理调参未验证，X870E `same_boot_verified=false` / `mp5_commit_verified=false` / `physical_unit_verified=false` 保持不变。

## R8.0–R8.5 总集成、离线全矩阵与 GitHub Actions CI 44/44 全绿概要（2026-12-26）

R8 全阶段（R8.0–R8.5，19/19 工作包）已完成离线共享核心、驱动/HAL 45 函数矩阵、Qt5 GUI、无头 CLI、打包策略总集成、Windows + 离线 Ubuntu 24.04.5 LTS VM 全矩阵验收，以及分支 `codex/six-platform-panel-recovery` 提交 `62cf10e8` 上 **44/44 GitHub Actions CI 任务 100% 通过**，详见 **[R8 完整还原交付总览](r8-recovery-completion.md)**（关联 [R8 还原计划](r8-recovery-plan.md) · [新版 Linux 差异清册](validation/r8-linux-inventory.json) · [逐项缺口清单](validation/r8-linux-gaps.md)）：

- **共享核心与动作注册**：新增 17 个 `gui/core/r8*.cpp` 模块、18 个注册入口、**181** 个 R8 捕获动作（`119` 可编辑 + `62` 只读，覆盖 R8.1 路由/Raw VRM、R8.2 总线/VRM、R8.3 新板 `gpt_mb`/`nvl_mb3`/`NVLPressureChartWidget` + 8 个原未动本体 + 6 板遗留缺口、R8.4 S01–S10 363 个原未评分回调），经 `gui/core/board_panel.cpp` 统一分派且与 R7 既有表 0 冲突；CTest 增至 **135** 项（117 既有 + 18 新增）。
- **驱动/HAL 与合规锁定**：`port/kmod/octool_hwio.c`、`port/abi/octool_hwio_abi.h` 与 `port/hal/octool_hwio.{c,h}` 覆盖三版 `.ko`（6.2/6.8/6.17）45 函数矩阵并锁定 `port/ci/validate-local.py` SHA-256；Linux 真 POSIX 环境下 `verify_r85_packaging.py`（59/59、50 ELF / 0 RWE、`PK-01..08` 8/8、15/15 变异）、`inventory-r8-linux.py --check`、`check-r7-coverage.py --check` 与 `port/ci/validate-local.py` 全部通过。
- **GUI 与 CLI 集成**：`gui/main.cpp` 通过 `gui/r8_panels_mount.cpp` 在既有 0–8 页后挂载 `"R8 Panels"`（13 个离线安全子页）；`cli/r8_commands.cpp` 新增只读离线 `r8-actions` 命令（181 动作），71 条既有 CLI 命令 100% 保持原样。
- **本地 / VM / 云端 CI 已验证范围**：
  - **本地 + 离线 VM**：MSVC 19.44 **135/135**、静态 Clang 23.1.7 **135/135**（PE `135/135 bad_dynamic=0`）、Linux GCC 13.3 **135/135**、GCC ASan+UBSan **21/21**（0 泄漏/0 UB）、Qt 5.15.13 双后端 **634/634**、静态 Qt 5.15.18 EL8 SDK（0 动态 `libQt5*`、Tab 9 13/13 子页、`window-probe`）以及 `port/hal` + 6/6 多内核桩（含 RHEL 9.5）全部通过。
  - **GitHub Actions CI（`62cf10e8`，44/44 全绿）**：Round 1（`459acbaf`）暴露的 GCC 15 `-Werror=stringop-overflow=`（`r84_s02b_board_eng.cpp:761`）、GCC 14/15 `-Werror=dangling-reference`（6 文件 9 处 `{std::make_pair}/{qMakePair}`）及静态 Qt 5.15.18 `-no-icu` `QFileDialog` `directoryLoaded` 竞态（`regression.cpp`）已于 `62cf10e8` 全部闭环；随后 [`portable core`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51817244824) **4/4**（`ubuntu-22.04`/`24.04`+ASan/UBSan、`macos-15`、`windows-2022` 各 `135/135`）、[`headless CLI`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51817244754) **13/13**（11 发行版含 `el7..10`/`ubuntu20.04..26.04`/`debian11..13`）、[`portability`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51817244784) **26/26**（Rocky 8 / OL7 静态 Qt 5.15.18 各 `301/301`、11/11 真实 Kbuild `.ko`+QEMU `insmod`、11/11 原生桌面打包+`polkitd`/`pkexec`+`window-probe`+`check_elf`、确定性源码包）及 [`kmod-eexist.yml`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51820593635) **1/1**（`Linux 7.0.0-1020-azure` 真实 Kbuild+`insmod`+`-EEXIST`+`caps_valid: true`+`rmmod`）全部通过。
- **仍需真实物理主板硬件验证的边界**：全部实板及新增外设的真实主板 VRM/EC/SMU/PCIe/I3C/SVID/PMIC 事务与物理调参效果均未做真机验收，实机 SPI EC 刷写保持拦截边界；X870E `same_boot_verified=false` / `mp5_commit_verified=false` 与 WRX90E BIOS 1405 外部硬件未知项继续严格保留。

下面的 R7 数字继续沿用旧版固定样本与台账（由 `check-r7-coverage.py --check` 独立守护）。

## R7 六个平台与全项目覆盖

R7 实现提交为 `ae3f0e1`，接续 R6 基线 `ef08469`。以两份固定的 OCTool 1.5.06 原件、WRX90E BIOS 1405 和 ProArt X870E BIOS 2503 为依据，**521 个有明确定义的控件、字段、操作结果及验收项中，329 个已有离线产品对照（63.15%），13 个只缺所列真机证据（2.50%），171 个已经研究但仍有软件或固件缺口（32.82%），8 个确认尚未还原其功能本体（1.54%）**。六块实板本轮采集均为零。每一项在台账中有唯一标识、适用板型、证据和判定范围。[逐项台账](validation/r7-coverage.json) · [重算程序](../analysis/tools/check-r7-coverage.py) · [两份原件的全局清册](validation/r7-project-qt-census.json)

| 平台 | 可核对项 | 离线已还原 | 仅缺真机 | 已研究、仍有缺口 | 功能本体未动 | 已还原占比 |
|---|---:|---:|---:|---:|---:|---:|
| WRX90E | 34 | 23 | 2 | 9 | 0 | 67.65% |
| W790 | 55 | 52 | 2 | 1 | 0 | 94.55% |
| W890 | 75 | 62 | 2 | 11 | 0 | 82.67% |
| TRX50 | 50 | 30 | 2 | 16 | 2 | 60.00% |
| Z790 | 194 | 87 | 2 | 105 | 0 | 44.85% |
| X870E | 103 | 69 | 3 | 31 | 0 | 66.99% |
| 跨板系统功能与既有公共操作 | 30 | 24 | 0 | 0 | 6 | 80.00% |
| **去重合计** | **521** | **329** | **13** | **171** | **8** | **63.15%** |

分母的单位是一个能单独核对的结果，例如一个原编辑框的普通反馈、一个排在确定位置的时序值、一条板型判断或一次必须在实板上取得的对照。每种结果只计一次。四个通道对同一 ADL Times 行的验证仍算一项。WRX90E 和 TRX50 共用原类 `tr5_mb2` 的 20 个控件，因此表中 541 次板型归属折合 521 个不同结果。跨板组的 30 项包含 14 个 R7 共享捕获动作、10 个以既有验证为依据的公共操作，以及 6 个仅核到原窗体的功能。此百分比适用于这组逐项列出的对象，各列独立四舍五入。[六平台原清册生成器](../analysis/tools/check-r7-panel-inventories.py) · [R1–R4 端到端结果](validation/r1-r4-closeout.json) · [R5](validation/r5-regression.json) · [R6](validation/r6-regression.json)

| 平台 | 实际原件、已恢复的代表结果和剩余工作 |
|---|---|
| WRX90E | 原命名面板与 EC 查看器共 24 个可编辑、选择或点击的控件。两版可复核 bank 输入、页面发布和窗口生命周期，Windows 命名面板的编辑读取和后续标签发布已有独立证据。1405 可从正常请求追到槽 5 的队列及活动字。三个独立调整/借用函数的正常来路、第二页选择器、Timer0 实际频率与分频、封装引脚及 PWM/DAC 换算仍待证。Windows 线程在 GUI 取页过程中改写数据的交错也仍有软件证据缺口。[原件清册](validation/r7-wrx90-inventory.json) · [8051 调用来源](validation/r7-wrx90-a-rea.json) · [整页发布](validation/r7-wrx90-b-sim.json) · [两版本与公共操作](validation/r7-wrx90-edition.json) |
| W790 | 主板和独立 VRM 共 53 个操作控件，其中主板有 18 个编辑框，独立 VRM 窗口有四行，每行七个输入控件和一个 Apply 按钮。R1–R7 覆盖普通供电、负载线、OCP、MC_VCCD 及双时钟反馈。第一枚 Apply 已能按顺序组合四路控制器电压。MC_VCCD 和三路 EC 有单独的原件、样本与产品结果。八路一次提交的完整顺序及中断后状态仍需对照。[18 行与四路 VRM 原件](validation/r7-w790-inventory.json) · [独立 VRM 四行](validation/r6-w790-a-sim.json) · [MC_VCCD](validation/r6-w790-b-sim.json) · [双时钟](validation/r7-w790-d-sim.json) · [四路组合实现](../gui/core/r7_w790_platform.cpp) |
| W890 | 主板和独立 VRM 共 73 个操作控件。六个主板输入与后续标签、五个 EC 回字、四路负载线，以及独立 VRM 的六行控件都有普通路径证据。每行有七个输入控件和一个 Apply 按钮。五个直接 EC 编辑的写入体、整枚主/次 Apply 的组合行为、Dis OCP 的控制器效果仍有缺口。隐藏 BCLK 控件及空回调已有原件记录。[原件与 19 个主板读数](validation/r7-w890-inventory.json) · [EC 标签](validation/r7-w890-b-sim.json) · [六个主板输入](validation/r7-w890-d-sim.json) · [独立 VRM](validation/r6-w890-b-sim.json) |
| TRX50 | 原命名面板与备用面板共 46 个操作控件。已覆盖命名面板显示、备用时钟和八框反馈。备用第一枚 Apply 的十二框及 Enable 已有 Linux 正常路径，Windows 全槽仍待证。命名面板第二枚 Apply 的 Windows 弹窗前发布顺序与 Linux 不同。另有三个随备用路由显示的窗口实例，属于 `am5_tuners`、`am5_vrm_module` 两种原类。两个不同标题的 VRM 实例共计一个功能本体。这两种窗口各自的调参操作尚未移植。[三个原构造及显示点](validation/r7-trx50-inventory.json) · [备用第一枚 Apply](validation/r7-trx50-b-rea.json) · [八框反馈](validation/r7-trx50-c-sim.json) · [命名面板发布](validation/r7-trx50-d-sim.json) |
| Z790 | `intel_ctl` 有 14 个已绑定的原按钮和 19 项 Settings。索引 5–10、17–18 的普通请求或报告已有直接对照，其他 11 项目前只能核到选择与显隐或通用 B7 功能。Linux MMIO 原页面每次显示 109 行，其中 31 行已有专门的原格式器捕获和产品解码，另 78 行在原页面可见。ADL Times 四个通道共核对 176 个值，计 44 个行位置。Windows 逐行等价、数值编辑以及 41 个保存名与 44 个描述符的下游绑定仍待证。另有 83 个字段的通用 B7 寄存器表，其采样和发布规则独立。[原件及两种格式器](validation/r7-z790-inventory.json) · [MMIO 新字段](validation/r7-z790-a-sim.json) · [Settings 写槽](validation/r7-z790-b-rea.json) · [四个 Linux 通道与 Windows 发布点](validation/r7-z790-c-rea.json) · [V/F 枚举](validation/r7-z790-d-sim.json) |
| X870E | 301 个公共 PM 字中，45 个已有具体字段，R7 新增 15 个，合计 **60/301（19.93%）**。其余 241 个索引仍可按原始布局核对，功能名称、有效性或用途尚未逐字确定。语义分母采用已辨识的 60 个字段。18 个逐核行与 12 个逐目标行里，22 个有已知软件单位，8 个保留未标定的原量。本轮能重算其中三行的计数率。外部回复来源、运行时校准、真实核心映射仍有固件或采集缺口。独立输入的 `same_boot_verified`、`mp5_commit_verified` 都为 false。[PM 和固件清册](validation/r7-x870e-inventory.json) · [15 个新增字段](validation/r7-x870e-b-sim.json) · [三行计数率](validation/r7-x870e-c-sim.json) · [HOB 对照与证据边界](validation/r7-x870e-d-sim.json) |

13 个仅缺真机的项目有明确的验收对象。每块板各占两项，一项是实际身份与原启动路由，一项是已有离线解码的实板普通读回。六种读回依次为 WRX90E 稳定 EC bank、W790 双时钟、W890 五路 EC、TRX50 两路负载线、Z790 只读 Linux 通道页，以及 X870E 精确版本 PM 快照。第十三项是 X870E 两份捕获确实来自同一次物理启动的独立归属证据。其余仍需补原函数、协议、固件单位或发行版等价性的项目保留在“已有研究、仍有缺口”。[既有硬件验收清单](hardware-acceptance.md) · [六种启动路由](validation/r7-global-route-rea.json) · [X870E 独立文件反例](validation/x870e-same-boot-audit.json)

### 原函数与全项目原菜单

另以一个原类成员函数或一个固定固件入口为单位，逐项评估 **144 个函数**。26 个函数的限定正常行为已有原件和产品对照（18.06%），110 个部分恢复（76.39%），8 个功能本体尚未移植（5.56%）。这个分母把同一函数服务于多个板型的情况合并。例如 W790/W890 的同一个主板菜单、两块 TR5 的同一个 `refresh`、AMD 和 Intel 公共路由，以及从多个证据重复到达的时序格式器都只占一项。真实硬件采样按上表独立计数。[逐函数地址、归属与判定](validation/r7-coverage.json) · [两版软件源窗口](validation/r7-shared-rea.json) · [固件源窗口](validation/r7-firmware-rea.json)

| 平台 | 已评估原函数 | 限定正常行为已还原 | 部分 | 功能本体未动 |
|---|---:|---:|---:|---:|
| WRX90E | 19 | 4 | 15 | 0 |
| W790 | 19 | 5 | 14 | 0 |
| W890 | 22 | 6 | 16 | 0 |
| TRX50 | 17 | 3 | 12 | 2 |
| Z790 | 63 | 3 | 60 | 0 |
| X870E | 17 | 2 | 15 | 0 |
| 公共功能 | 15 | 4 | 5 | 6 |
| **按原函数去重** | **144** | **26** | **110** | **8** |

更早的原 ELF 分派实验在 39 个应用类中，从 **451 个 Qt 方法索引**分别到达 **451 个真实目标地址**。其中有 88 项也在这次的 144 函数表中。两个索引合计 **507 个有名字的原入口**，其中 363 项在本次函数体评级范围以外。这批方法包括通过合成 Qt 调用到达的成员。ELF 全文件共有 **42,122 个有符号的不同函数地址**，Windows PE 有 **31,884 个不同的展开记录起点**，后者可以包含同一函数的不同代码段。两版完整的原菜单到原生叶函数调用图仍未知。[39 类分派与 451 个目标](legacy-qt-callbacks.md) · [逐地址回放](validation/legacy-qt-callbacks-windows.json) · [ELF/PE 全文件原始统计](validation/r7-project-qt-census.json)

Linux 的 Qt 元对象清册有 720 类、3,067 个方法、2,201 个槽，Windows 有 358 类、1,895 个方法、1,756 个槽。类名并集为 835，两版共有 243 个。这里包括 `QObject`、`QTimer`、`QWidget` 等外部框架和工作线程。对四种拥有完整控件枚举的板型，可核对 176 个不同的原编辑框、选择框和按钮。Z790 按原按钮、选择项、格式器行计数，X870E 按固件字段及操作计数。[Qt 清册](validation/r7-project-qt-census.json) · [原控件分母和逐对象名](validation/r7-coverage.json)

两份原 `MainWindow::setupUi` 分别构造 87/91 个 `QAction`，其中 82/86 个挂入菜单。按对象名跨版本合并，得到 92 个已构造动作、**87 个在至少一版挂入菜单的动作**。21 个有路由或相关功能的实质研究，6 个可以核实仅还原启动菜单文字，60 个在这份清册中尚未逐一核定业务功能。那 6 个为 ARC Monitor、Cryo Cooler、DRAM RGB、Force Sensor（Windows 标题 Mount Compass）、Serial Mon 和 WHEA Monitor。每个都已用固定原 ELF 中由菜单函数直接调用原窗体构造函数的指令核对，并与当前 GUI、CLI 和捕获分派入口对照。加上前述两个 TRX50 调参窗，共有 8 个能够明确指出的未移植功能本体。[原菜单构造和挂载](validation/r7-global-init-rea.json) · [六条原调用与逐项菜单状态](validation/r7-coverage.json) · [现有产品页](../gui/main.cpp) · [受支持的菜单路由](../gui/core/r7_global_route.cpp)

产品入口单独核到 **71 条一级 CLI 命令**、**111 个“捕获板名 × 动作”分派**、**94 个不同动作名**。同一个动作可同时接受两个板名。原生 PM、HOB、内存时序等文件还可走各自已有的专用入口。将 188 份原样板级捕获文件与 18 个派生读回或共有板型输入交给公共解码入口，两种编译器各得到 205 个接受结果，以及一个按预期返回 `-22` 的 W890 短块。111 种分派均至少有一个接受结果，4,319 条发布字段的完整规范化输出在两种编译器上一致。[原面板分派](../gui/core/board_panel.cpp) · [CLI 解析](../cli/commands.cpp) · [输入和输出摘要](validation/r7-coverage.json) · [MSVC 回归](validation/r7-msvc-regression.json) · [Clang 回归](validation/r7-clang-regression.json)

复算可运行 `python analysis/tools/check-r7-coverage.py --check`。程序核对六条原 ELF 菜单构造调用、六板控件、原函数和产品注册。另加 `--product-probe <可执行文件>` 会重新执行 206 个公共解码输入并检查每个返回码、发布字段及输出摘要。探针可由仓库中的公共入口程序和 `cli/json.cpp` 链接同一版共享核心生成。真实 Qt 文件选择和界面断言另有专门结果。[复算工具](../analysis/tools/check-r7-coverage.py) · [探针源码](../analysis/tools/r6-workstation-boundary-probe.cpp) · [Qt 文件选择与界面回归](validation/r7-gui-integration.json)

## R6 及早期还原记录

六平台 R6 从 `a21e034` 接续，实现提交为 `17a64a6`。WRX90E BIOS 1405 已确认两个槽 5 正常请求源。EC 第 2 页索引 `0x24` 和调度器的 `F8A5.bit4` 经银行 7 到达 `0xa722`。越界值仍可从第 2 页读回。正常启动的 100 条 GPIO 配置与独立 Timer0 借用函数已有原指令证据。实际引脚、PWM/DAC 换算、服务毫秒周期和该借用函数的正常调用者仍待证。Windows `tr5_mb2` 的首次刷新与 Apply 已分别接入 FCH 两笔独立返回。[8051 原件](validation/r6-wrx90-a-rea.json) · [银行视图独立解码](validation/r6-wrx90-sleigh.json) · [Windows 原窗口](validation/r6-wrx90-b-rea.json)

W790 新增独立 VRM 四路负载线与主板 MC_VCCD。W890 新增 B0/A4 与 AC 电压刷新及独立 VRM 四个非 MC 电源行。TRX50 备用窗口新增首路供电、八框 Apply，主窗口可分别查看待写页和后来读回的页。Z790 补入六个时序字段、独立 tREFi 来源和 OCMB 两种倍频操作。X870E 补入 `0x7cac` 配置恢复、两次 MP5 重建各自更新的字段、以及 PM 公共字 288、289、294。两份独立输入的 `same_boot_verified`、`mp5_commit_verified` 均保持 false。[GUI、CLI 与 R6 样本](original-board-panels.md#第六轮双线复验) · [六平台原函数与 R7 方向](validation/r6-platform-summary.md)

R6 冻结实现的 Windows MSVC、Clang 共享核心各通过 83/83 项，零告警、零失败、零跳过。十二轨原件回放 13,638 次，独立模拟 21,862 项。六个平台与两项跨板复核另通过 1,460 次原件执行、2,408 次公共入口调用。新标记 35 项 `legacy_quirk`，另复验既有标记 17 项。无网 Linux CLI 通过 4,114 个实际子进程，其中 R6 占 4,036 个。Qt 5.15.13/XCB 的六平台用例连同初始化、收尾通过 8/8，邻近 R5 兼容验证通过 6/6。双版本 Qt 全套与既有 1,780 份 CLI JSON 留待推送前收口。[冻结回归](validation/r6-regression.json) · [CLI](validation/r6-cli.json) · [XCB 文件选择与控件](validation/r6-gui-integration.json) · [证据与计数](validation/r6-evidence-audit.json) · [R6 怪癖索引](legacy-quirks.md#r6-新增见证)

六平台 R5 从 `33c1619` 接续，实现提交为 `fac7eea`。WRX90E BIOS 1405 已从 Timer0 中断追到槽 5 的活动字。阶段 1、3 调用 `0x2033`，中断能够合并。`XDATA[0x1052:0x1053]` 存放活动字，原始限值为 288 和 511。启动校验回退分支用选择器 `0x25` 设置 `XDATA[4].5`，运行固件的初始化另经 `0xa661`。实际引脚、PWM/DAC 换算和 Timer0 输入频率仍待证。[8051 指令、触发与输出边界](validation/r5-wrx90-a-rea.json)

W790 新增 `0xbe` 两路 OCP、`0xbc` 四框联动以及两台设备的完整八框 Apply。W890 的 MC 按钮写 `0x80`，从 `0xac` 刷新，主板的 OCP 标签与独立 VRM 窗口也有各自的来源。两块 TR5 主板的写等待可保留已经生效的第一路和界面的旧值。备用 `tr5_mb` 手工时钟按钮与 Windows `tr5_mb2` 的 **Apply BCLK** 已按原菜单分别接入模拟捕获。Z790 新增五个时序字段、两种来源的 `trefsbrd` 及 B7 两个 TVB 操作。X870E 新增公共表索引 295 的四字节字段、逐目标行 8 的生产条件和 MP5 接收表逐档比较。跨文件的 `same_boot_verified` 保持 false。[模拟入口与样本](original-board-panels.md#第五轮双线复验) · [12 条轨道的验证记录和 R6 方向](validation/r5-platform-summary.md)

冻结实现的 Windows MSVC、Clang 共享核心各通过 71/71，25 个原件、边界与审计生成器完成复核。无网 Linux CLI 通过 999 个实际子进程，其中 R5 为 965 个。单版本 Qt 5.15.13 的 XCB 定向测试 8/8 通过。十二轨主报告有 4,617 次原件回放和 38,996 项独立模拟输入，新增 27 项原版怪癖。双版本 Qt 全套和 1,780 份 CLI JSON 留待下次收口。[冻结回归](validation/r5-regression.json) · [CLI 断言](validation/r5-cli.json) · [GUI 控件与样本](validation/r5-gui-integration.json) · [R5 怪癖索引](legacy-quirks.md#r5-新增见证)

2026-12-08 完成六平台 R1–R4 本地收口。还原基线为 `506235e`，测试源码为 `4c4b6b7`。Windows 和 Linux 的共享核心各通过 59/59 项。无网 Ubuntu 上 Qt 5.15.13、5.15.18 各通过 285 项，零失败、零跳过。真实 XCB 桌面在 10 套独立空配置中覆盖全部 52 份变更样本。Linux CLI 通过既有 98 组场景和 1,780 份 JSON，另覆盖六平台 R1–R3 的 101 次公共入口调用、R3 的 112 次原指令对照和 R4 的 140 次子进程断言。输入均来自模拟后端或离线文件，六平台实板验收仍待进行。[收口结果](validation/r1-r4-closeout.json) · [逐项日志](validation/r1-r4-closeout-logs.tar.gz) · [原版怪癖索引](legacy-quirks.md) · [面板和文件选择核对](original-board-panels.md#r1r4-收口验证)

两套 Qt 在 QEMU 的 `max` 和 `Nehalem` CPU 模型上使用各自相同的二进制，四次全量运行均通过。另在 `max` 上单跑 `pmNativeCcdMapping` 时，Qt 5.15.13 的 Fusion 离屏绘制收到 `SIGSEGV`。给该次单测设置 `QT_NO_CPU_FEATURE='avx512f avx2 avx'` 或 `QT_STYLE_OVERRIDE=Windows` 均可通过。全量测试使用默认样式和 Qt CPU 特性。[单测对照及调用栈](validation/r1-r4-closeout-logs.tar.gz)

从 `51135ba` 继续的六平台 R4 已把 W790 的两路 OCP 与三路电压 Apply、W890 的两排 MC 控件与备用地址探测、两块 TR5 的构造器及第二枚 Apply、Z790 的两组独立时序读取接入模拟后端。WRX90E BIOS 1405 已追到 TMC 两字节的 8051 消费者、范围检查和队列，每次服务最多移动 8 个原始计数，物理单位仍待证。ProArt X870E BIOS 2503 已补 12 个逐固件目标 PM 行及首枚 APOB 描述符与独立容器的比较。Curve Shaper 的跨实例反例能得到相同的 15 项接收表，`same_boot_verified=false`。实现提交 `2294c76` 通过 59/59 个本机共享核心测试，23 份独立回放 JSON 与归档逐字节一致，140 个真实 Linux CLI 子进程均返回预期结果。六个平台的实板验收均待进行。[GUI、CLI 与模拟输入](original-board-panels.md#第四轮双线复验) · [12 条轨道的指令、验证和 R5 方向](validation/r4-platform-summary.md)

从 `d85b6a9` 继续的[六平台第三轮](original-board-panels.md#第三轮逐项复验)已在共享核心、GUI、CLI 接通 W790 的 FAON/EHV 负载线、W890 的 EHV_1.8v_In、WRX90E 写 TMC 后的独立 EC 网格、TRX50 的整页刷新、Z790 的 kmod tPPD 失败状态，以及 ProArt X870E BIOS 2503 / SMU 98.84.0 的逐行 HOB/PM 对照。原指令和产品均以模拟输入复验。本轮没有板级真机测量，X870E 的同次启动问题留待新的成对采集。

从 `c9ca1e9` 继续的[六平台第二轮](original-board-panels.md#第二轮逐项复验)已接入 W790 两路负载线、W890 双 VRM 目标、两块 TR5 的第一枚 Apply、Z790 双来源 tPPD，以及 X870E 主机配置与 SMU 文件的逐点比较。用户提供的原版 Linux ELF 与回放输入的 SHA-256 一致。X870E 的物理同次启动仍缺采集记录，六平台板级验证均使用模拟后端。

2026-12-08 的[六平台面板与固件回放](original-board-panels.md)接通了 W790/W890 的 EC 与 VRM 字段、WRX90E/TRX50 的时钟与负载线模拟、Z790 两个邮箱时序字段，以及 X870E 保存区的特性掩码。ASUS ProArt X870E-CREATOR WIFI BIOS 2503 两条已验证的 DXE 初始化及上传路径均从模板取得 15 个基线初值。各项均经模拟，真机验收待做。

2026-12-04 的 [9950X3D 还原记录](amd-granite-restoration-2026-12-04.md)同步加入 Curve Shaper 配置与 MP5 接收表的 GUI/CLI 离线逐点对照，并补充槽位保存、核心映射、计数参考和 SVI3 回读证据。云端 44 项通过，含 EL7。

2026-12-03：[9950X3D 本轮还原](amd-granite-restoration-2026-12-02.md)同步加入 Curve Shaper 配置离线预览，GUI 与 CLI 均显示基线、保存值、限幅结果及发送计数。新增四项固件回放，追到 APOB 描述符、供电轨寄存器响应和模型加项的来源。云端 44 项全部通过，含 EL7。

<!-- amd-granite-5055a86 -->
2026-11-08：[9950X3D 本轮验证](amd-granite-validation.md)通过 44/44 云端任务；46 组固件证明与本地结果一致，REA 实际分析十个 UEFI 模块。GUI/CLI 同步加入 Curve Shaper 单档位保存偏移写入、全表旧值检查与五字回读，以及按原始分配器确认的 528 字节核心状态 HOB 只读导入。保存表匹配不代表下游应用；HOB 不建立 PM、物理 CCD 或 OS 绑定。新增 rails 自动策略和模型校准边界证据，仍未确认八行物理单位、五个配置值单位及第二 rails 独立写入／回读。[用法与证据](amd-granite-controls.md)；源码与 33 个安装包位于 `dist/gui-cli-amd-granite-5055a86/`。以下保留历史阶段记录，以本段和当前验证报告为准。
<!-- /amd-granite-5055a86 -->

<!-- amd-pm-ccd-168a618 -->
2026-10-26：[PM 固件 CCD 映射验证](amd-pm-ccd-validation.md)已通过 44/44 云端任务；GUI/CLI 同步提供 `--map-ccd`。适用 Shimada SMU 115.46.0，9950X3D 的 Granite Ridge 路径、字段单位和第二 rails 回读仍待恢复。源码与包：`dist/gui-cli-amd-pm-ccd-168a618/`。
<!-- /amd-pm-ccd-168a618 -->

<!-- amd-pm-ccd-mapping-current -->
新增 [PM 固件 CCD 槽位映射](amd-pm-ccd-mapping.md)：GUI 与 CLI `--map-ccd` 同步支持精确 SMU 115.46.0 的存在掩码查询、稀疏编号映射和前后复核。OS CPU/APIC 对应、逐核/CCD 物理单位及第二 rails 回读仍未完成。
<!-- /amd-pm-ccd-mapping-current -->

<!-- amd-fmax-readback-fca0725 -->
2026-10-26：GUI / CLI 同步恢复 **Fmax 固件设置回读与写后校验**，限定 SMU 115.46.0。

- [协议与用法](amd-fmax-readback.md)：`6Eh` 读取，`70h` 写入；比较旧 MHz 和能力字，报告实际回读及是否匹配。CLI 设置现在要求 `--expect-mhz`。
- [本轮验证](amd-fmax-readback-validation.md)：44/44 云端任务；11 Linux 目标含 EL7，各 231 Qt 测试、1521 CLI JSON；12 次内核 VM。
- REA / Ghidra 继续静态研究：11472 个合成指令编码、510 个 Fmax 设置案例及 420 次回读。近似浮点仍保留未知语义；逐核/CCD 物理标签和第二 rails 协议尚未闭合。
- 源码与 33 个包：`dist/gui-cli-amd-fmax-readback-fca0725/`，附 SHA256。读回的是共享上限，真实硬件频率和功耗未验收。

下文为此前阶段记录，旧 Fmax 仅命令确认的状态以本次更新为准。
<!-- /amd-fmax-readback-fca0725 -->


<!-- amd-power-adjustment-f479d1d -->
2026-10-26：GUI / CLI 同步新增 **共享 power adjustment 读写与存储值回读**。

- [协议与用法](amd-power-adjustment.md)：仅 SMU 115.46.0；A8 为有符号计数，A7 接受 −10…5。核对旧值、能力与身份，写后读回；不是功耗表偏移，物理单位尚未确认。
- [本轮验证](amd-power-adjustment-validation.md)：应用 `f479d1d`；47/47 云端任务，11 Linux 目标含 EL7，各 229 Qt 测试、1504 CLI JSON；12 次内核 VM。
- REA 重新核对原版 3 个函数；SMU 1385 / MP5 637 个函数，新增 1829 个原指令回放案例。MP5 已追至调节值的计算入口，后续解码与物理意义仍待确认。
- 本轮源码与 33 个包：`dist/gui-cli-amd-power-adjustment-f479d1d/`，附 SHA256。逐核/CCD 字段意义、第二 rails 消费/读回和真机验收仍未完成。

以下为此前阶段记录；旧功能数量以当前更新为准。
<!-- /amd-power-adjustment-f479d1d -->


<!-- amd-firmware-pm-472e785 -->
2026-10-26：GUI / CLI 同步恢复 **八种 PM 表的逐核 / CCD 存储区**，修正 OC 模式状态位。

- [数组用法与真实边界](amd-pm-core-ccd.md)：18 行 core、13 行 CCD；最多新增 2512 个值。旧 VDDG 两项误映射已撤回；当前共 532–2730 个存储字段、14 个视图。
- [固件与 REA 研究](amd-smu-firmware-research.md)：72 个复制案例、20160 个 rails 原指令案例。rails 需要先启用 OC，索引是状态槽；第二物理轨和回读尚未证实，运行时写入仍未开放。
- [整批验证](amd-firmware-pm-validation.md)：应用 `472e785`，43/43 云端任务；独立研究 1/1。11 Linux 目标含 EL7，各 225 项 GUI、1465 CLI JSON；12 次内核 VM。
- OC 可用性是 bit 0，运行状态是 bit 16；PM 快照上限 1 MiB，GUI / CLI 导入互通。
- `dist/gui-cli-amd-firmware-pm-472e785/` 含 33 个包及源码。单位、物理映射与真机验收仍待完成。

以下保留历史记录，旧字段数量、状态位和未启用数组的结论以上述更新为准。
<!-- /amd-firmware-pm-472e785 -->


<!-- amd-pbo-query-5f41602 -->
2026-10-26：GUI / CLI 同步新增 **Shimada LN2 状态与逐核性能原始字查询**。
应用实现 `5f41602`，GUI/Linux 测试修正与研究提交 `e7cb847`；性能字不解释为瓦特或物理核心。

- [功能用法](amd-pbo-queries.md)、[整批验证](amd-pbo-query-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；核心 443 场景组，CLI 各 1465 JSON，GUI 各 224 项，12 次内核 VM。
- [REA 研究](amd-pbo-query-research.md)：10 函数、848 次原指令实验；VF 数据源及 SoC helper 仍不能证明逐核/CCD 布局或 rails 写入。
- `dist/gui-cli-amd-pbo-query-5f41602/` 含 33 个包与源码；尚未进行真机验收。

以下保留历史记录。
<!-- /amd-pbo-query-5f41602 -->


<!-- amd-curve-all-40d723a -->
2026-10-26：GUI / CLI 同步新增 **Shimada 全核 Curve Optimizer**，应用验证提交 `40d723a`。
完整能力字比较后单次发送 `07`；CO 为 `-50..50` 计数，只有固件确认，没有全核回读。

- [功能用法](amd-curve-all.md)、[整批验证](amd-curve-all-validation.md)：43 个主要任务及 2 个补充视觉任务通过。
- 11 个 Linux 目标含 EL7；核心 436 场景组，CLI 各 1421 JSON，GUI 各 220 项，12 次内核 VM。
- [REA 研究](amd-curve-all-research.md)：8 个函数、120 次原指令实验，新增 PM 长度约束；逐核/CCD 布局与 rails 写入仍未完成。
- `dist/gui-cli-amd-curve-all-40d723a/` 含 33 个包及源码；未进行真机调参验收。

以下保留历史记录。
<!-- /amd-curve-all-40d723a -->


<!-- amd-pm-native-1ad6db9 -->
2026-10-26：最新交付源码提交 `1ad6db9`，GUI / CLI 同步新增 **Shimada 原生 PM 表采集**。
要求固件返回长度与精确版本一致，读取后复查元数据；错误时不发布部分缓冲区。

- [用法](amd-pm-native.md)、[整批验证](amd-pm-native-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；核心 429 场景组，CLI 各 1386 JSON，GUI 各 216 项；12 次内核 VM。
- `dist/gui-cli-amd-pm-native-1ad6db9/`：33 个包、精确云端源码、更新用户源码及校验表。
- [REA 研究](amd-pm-native-research.md)：10 个函数、1433 次传输/VID 实验及 12 次校准实验，确认旧 PM 完成检查缺失、VID 编码分歧和校准后的布局冲突。
- 核心/CLI 验证提交为 `65a370f`，Linux 为 `1ad6db9`；291 个运行/构建路径逐文件一致。
- 逐核/CCD 布局、rails 写入与真机验收仍未完成；采集不证明采样新鲜度、原子性或物理映射。

以下保留历史记录。
<!-- /amd-pm-native-1ad6db9 -->


<!-- amd-oc-cores-8c85a28 -->
2026-10-21：最新生产验证提交 `8c85a28`，GUI / CLI 同步新增
**同一 CCD 内显式核心列表的频率设置**。每核重查能力与身份，首错停止并报告部分完成状态。

- [用法](amd-manual-oc.md)、[整批验证](amd-oc-cores-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1359 JSON、GUI 各 212 项、核心 422 场景组；12 次内核 VM。
- `dist/gui-cli-amd-oc-cores-8c85a28/`：33 个包、精确云端源码、更新用户源码及校验表。
- [REA 研究](amd-oc-cores-research.md)：八个原函数、768 组原指令边界实验；不沿用原版无条件八核循环。
- 频率只有固件确认，物理映射/真机验收未验证；逐核/CCD 遥测、rails、动态内存/EC 及其它平台仍未完成。

以下保留历史记录。
<!-- /amd-oc-cores-8c85a28 -->


<!-- amd-manual-oc-f4332b7 -->
2026-10-21：最新生产验证提交 `f4332b7`，GUI / CLI 同步新增
**Shimada 手动 OC 模式切换、全核及明确单核频率设置**。模式位可回读；频率仅有命令确认。

- [用法](amd-manual-oc.md)、[整批验证](amd-manual-oc-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1315 JSON、GUI 各 208 项、核心 415 场景组；12 次内核 VM。
- `dist/gui-cli-amd-oc-frequency-f4332b7/`：33 个包、精确云端源码、更新用户源码及校验表。
- [REA 研究](amd-manual-oc-research.md)：十个 REA 函数、十二函数 1217 条原指令回放；发现平坦单核编号换算冲突，新接口使用明确 CCD/core。
- 逐核/CCD 遥测、rails 写入、动态内存/EC 及其它平台仍未全部完成；物理映射和真机验收未验证。

以下保留历史记录。
<!-- /amd-manual-oc-f4332b7 -->


<!-- amd-pbo-limits-3b374a0 -->
2026-10-21：最新生产验证提交 `3b374a0`，GUI / CLI 同步新增
**Shimada PPT、TDC、EDC 和温度限制单项设置**，返回固件接受状态；实际限制回读尚未验证。

- [用法](amd-pbo-limits.md)、[整批验证](amd-pbo-limits-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1251 JSON、GUI 各 203 项、核心 405 场景组；12 次内核 VM。
- `dist/gui-cli-amd-pbo-limits-3b374a0/`：33 个包、精确云端源码、更新用户源码及校验表。
- [REA 后续研究](amd-pbo-dynamic-research.md)：十个函数、30 个动态内存与 281 个 EC 动态 EDC 原指令实验；新增三项本机分析回归。
- rails 写入、逐核/CCD 真实遥测、动态内存与 EC 自动策略仍未完成；真机验收未执行。

以下保留历史记录。
<!-- /amd-pbo-limits-3b374a0 -->


<!-- amd-pbo-fmax-layout-0d360d7 -->
2026-10-21：最新生产验证提交 `0d360d7`，GUI / CLI 同步新增
**Shimada Fmax 能力读取与命令确认、rails 离线编码、逐核/CCD PM 布局诊断**。

- [用法与 REA 研究](amd-pbo-fmax-layout.md)、[整批验证](amd-pbo-fmax-layout-validation.md)：43/43 主矩阵及 2/2 截图补充任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1221 JSON、GUI 各 199 项、核心 398 场景组；12 次内核 VM。
- `dist/gui-cli-amd-pbo-fmax-layout-0d360d7/`：33 个包、精确云端源码、更新用户源码和校验表。
- REA 分析 12 个函数；原指令覆盖 512 个熔丝输入、2 个访问故障、1025 个 rails 输入与 128 个跨版本构造组合。
- Fmax 仅确认命令，未验证实际频率；rails 写入和逐核/CCD 遥测解码尚未完成，真机验收未执行。

以下保留历史记录。
<!-- /amd-pbo-fmax-layout-0d360d7 -->


<!-- amd-pbo-scalar-7467c96 -->
2026-10-21：最新验证提交 `7467c96`，GUI / CLI 同步新增
**Shimada 1Ah/08h PBO Scalar 读取与设置**，包含旧值检查、六参数传输和精确回读。

- [用法](amd-pbo-scalar.md)、[整批验证](amd-pbo-scalar-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1200 JSON、GUI 各 195 项、核心 391 场景组；12 次内核 VM。
- `dist/gui-cli-amd-pbo-scalar-7467c96/`：33 个包、精确云端源码、更新用户源码和校验表。
- [REA 后续研究](amd-pm-percore-layout-research.md)：11 函数，79 个 PBO/邮箱场景、144 个功耗表布局组合。
- 逐核/CCD 功耗表、其它 PBO/曲线及真机验收仍未全部完成；已发现的布局冲突保留为可重放证据。

以下保留历史记录。
<!-- /amd-pbo-scalar-7467c96 -->


<!-- amd-curve-settings-8c5424b -->
2026-10-21：最新验证提交 `8c5424b`，GUI / CLI 同步新增
**Shimada 1Ah/08h 逐核及同 CCD 选核曲线设置**，包含旧值检查、逐核回读和部分完成报告。

- [实现与用法](amd-curve-settings.md)、[整批验证](amd-curve-settings-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1177 JSON，GUI 各 190 项，核心 381 场景组，12 次内核 VM。
- `dist/gui-cli-amd-curve-settings-8c5424b/`：33 个包、精确云端源码、更新用户源码及校验表。
- REA 完成 12 个函数分析；逐核/CCD PM 布局、自动物理映射、其它调参及真机验收仍未全部完成。

以下保留历史记录。
<!-- /amd-curve-settings-8c5424b -->


<!-- amd-pm-arrays-52f823d -->
2026-10-20：最新验证提交 `52f823d`，GUI / CLI 同步增加 **92 个 AMD PM GMI/DIMM/PCIe 数组值**，
PM 共 220 个显示字段、12 个视图。槽位表示原始存储顺序，物理目标、实际数量和单位未认证。

- [实现说明](amd-pm-arrays.md)、[整批验证](amd-pm-arrays-validation.md)：43/43 云端功能验证任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1154 JSON，GUI 各 185 项，核心 373 场景组，12 次内核 VM。
- `dist/gui-cli-amd-pm-arrays-52f823d/`：33 个包、精确源码、本地扩展源码与校验表。
- [REA 后续研究](amd-pm-rea-arrays.md)：两次成功分析，12 次函数查询、11 个不同函数；原版全部功能和真机验收仍未完成。

以下保留历史记录。
<!-- /amd-pm-arrays-52f823d -->

<!-- amd-pm-fabric-c3631f4 -->
2026-10-20：最新验证提交 `c3631f4`，GUI / CLI 同步增加 **27 项 AMD PM 原版链路与片内时钟监控值**，
按两组查看；连同既有字段共 128 项。名称、偏移与浮点存储已核对，物理单位、策略状态及目标仍未认证。

- [实现说明](amd-pm-fabric.md)、[整批验证](amd-pm-fabric-validation.md)：43/43 云端功能验证任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1132 JSON，GUI 各 181 项，核心 367 场景组，12 次内核 VM 启动。
- `dist/gui-cli-amd-pm-fabric-c3631f4/`：33 个包、精确源码、本地扩展源码及校验表。
- [REA 辅助研究](amd-pm-rea-followup.md)另记录；原版全部功能与真机验收仍未完成。

以下保留历史记录。
<!-- /amd-pm-fabric-c3631f4 -->

<!-- amd-pm-package-e2660cb -->
2026-10-20：最新验证提交 `e2660cb`，GUI / CLI 同步增加 **53 项 AMD PM 原版公共功耗与策略监控值**，
按五组查看；连同既有字段共 101 项。名称、偏移与浮点存储已核对，物理单位、策略状态及目标仍未认证。

- [实现说明](amd-pm-package.md)、[整批验证](amd-pm-package-validation.md)：43/43 云端功能验证任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1116 JSON，GUI 各 178 项，核心 362 场景组，12 次内核 VM 启动。
- `dist/gui-cli-amd-pm-package-e2660cb/`：33 个包、精确源码、本地扩展源码及校验表。
- [REA 辅助研究](amd-pm-rea-study.md)另记录；原版全部功能与真机验收仍未完成。

以下保留历史记录。
<!-- /amd-pm-package-e2660cb -->

<!-- intel-iccmax-dbe9206 -->
2026-10-18：最新验证提交 `dbe9206`，GUI / CLI 同步增加 **Alder Lake IA 电流上限读取与设置**。
九个明确型号/stepping 组合，按 SVID 拓扑定位共享 IA 轨；核验旧值和完整回读，保留其它位。

- [实现说明](intel-iccmax.md)、[整批验证](intel-iccmax-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1098 JSON，GUI 各 175 项，核心 357 场景组，12 套内核 VM。
- `dist/gui-cli-intel-iccmax-dbe9206/`：33 个包、精确源码、保留本地扩展的源码和校验表。

bit 31 模式语义未确认，置位时只读；不推断有效限流或无限流状态。其它型号和调参缺口仍保留，未做真机验收。以下为历史记录。
<!-- /intel-iccmax-dbe9206 -->

<!-- amd-pstates-electrical-d02f8fc -->
2026-10-18：最新验证提交 `d02f8fc`，GUI / CLI 同步恢复 **限定型号的 AMD P-state 电压与电流描述值**。
五个明确型号按 SVI2 / SVI3 解码；保留原始字段，增加关闭编码、保留位、虚拟化和失败状态。

- [实现说明](amd-pstates-electrical.md)、[整批验证](amd-pstates-electrical-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1055 JSON，GUI 各 169 项，共同核心 345 场景组，12 套内核 VM。
- `dist/gui-cli-amd-pstates-electrical-d02f8fc/`：33 个包、精确源码、保留本地扩展的源码和 SHA256。

数值来自 P-state 定义，不是实时电压、电流或 PBO 限制；其它型号与写入仍见还原清单。以下保留历史记录。
<!-- /amd-pstates-electrical-d02f8fc -->

<!-- intel-memory-temperature-02a2dcd -->
2026-10-18：最新验证提交 `02a2dcd`，GUI / CLI 同步增加 **DDR4 Rank 温度等级与刷新要求**。
B7/A700 内存读取现为 22 寄存器 / 83 字段，v6 快照兼容 v1–v5。

- [实现说明](intel-memory-temperature.md)、[整批验证](intel-memory-temperature-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1028 JSON，GUI 各 166 项，共同核心 339 场景组，12 套内核 VM。
- `dist/gui-cli-intel-memory-temperature-02a2dcd/`：33 个包、精确源码、保留本地扩展的源码和 SHA256。

温度类别是控制器存储值，新鲜度未核实，不代表实时摄氏度或实际刷新率。以下保留历史记录。
<!-- /intel-memory-temperature-02a2dcd -->

<!-- amd-pm-limits-687a5f7 -->
2026-10-18：最新验证提交 `687a5f7`，GUI / CLI 同步新增 **24 项 AMD PM 原版限制监控值**。
恢复名称、字节偏移和浮点存储值；单位与物理目标仍标为未核实，已有 24 项公共遥测保留。

- [实现说明](amd-pm-limits.md)、[整批验证](amd-pm-limits-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 1010 JSON，GUI 各 163 项，共同核心 335 场景组，12 套内核 VM。
- `dist/gui-cli-amd-pm-limits-687a5f7/`：33 个包、精确源码、保留本地扩展的源码和 SHA256。

新增项是原版监控存储值，不代表 PBO 设置、完整 PM 表或真机验收。以下保留历史记录。
<!-- /amd-pm-limits-687a5f7 -->

<!-- intel-memory-odt-cf3e50a -->
2026-10-18：最新验证提交 `cf3e50a`，GUI / CLI 同步增加 **Intel ODT 矩阵与写数据延迟配置读取**。
B7/A700 内存读取现为 21 寄存器 / 79 字段，快照 v5 兼容 v1–v4。

- [实现说明](intel-memory-odt.md)、[整批验证](intel-memory-odt-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 992 JSON，GUI 各 160 项，共同核心 330 场景组，12 套内核 VM。
- `dist/gui-cli-intel-memory-odt-cf3e50a/`：33 个包、精确源码、保留本地扩展的源码和 SHA256。

新增项是存储配置，不推断 ODT 激活、电阻值或有效 tCWL/IOL。原版全部功能和真机验收仍未完成；以下保留历史记录。
<!-- /intel-memory-odt-cf3e50a -->

<!-- amd-pstates-legacy-fc330a9 -->
2026-10-18：最新验证提交 `fc330a9`，GUI / CLI 同步恢复 **AMD 17h / 19h PStates 定义读取**，
保留 1Ah 支持；修正 DFS 09h 频率计算，增加原始编码、异常状态和切换 CPU 后旧结果丢弃。

- [实现说明](amd-pstates-legacy.md)、[整批验证](amd-pstates-legacy-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 968 JSON，GUI 各 157 项，共同核心 325 场景组，12 套内核 VM。
- `dist/gui-cli-amd-pstates-legacy-fc330a9/`：33 个包、精确源码、保留本地扩展的源码和 SHA256。

PStates 设置、完整物理量换算及其它剩余功能和真机验收仍未完成。以下保留历史记录。
<!-- /amd-pstates-legacy-fc330a9 -->

<!-- intel-hwp-package-783dd96 -->
2026-10-18：最新验证提交 `783dd96`，GUI / CLI 同步新增 **五项 HWP 包级请求设置**，
含共享封装范围提示、PECI 覆盖检查、完整上下文比较和读回验证。

- [实现说明](intel-hwp-package.md)、[整批验证](intel-hwp-package-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；CLI 各 939 JSON，GUI 各 154 项，共同核心 320 场景组，12 套内核 VM。
- `dist/gui-cli-intel-hwp-package-783dd96/`：33 个包、精确源码、保留本地扩展的源码和 SHA256。

原版全部功能及真机验收仍未完成。以下保留历史记录。
<!-- /intel-hwp-package-783dd96 -->

<!-- intel-hwp-requests-fb09aea -->
2026-10-13：最新验证生产提交 `fb09aea`。GUI / CLI 同步恢复 **HWP 封装请求、PECI 覆盖和通知/历史**，
按能力最多新增 25 项只读信息，并补齐本地设置的覆盖/极性上下文核验。

- [实现说明](intel-hwp-requests.md)、[整批验证](intel-hwp-requests-validation.md)：43/43 云端任务通过。
- 11 个 Linux 目标含 EL7；各 CLI 26 CTest / 911 JSON，GUI 151 项，共同核心 316 场景组；12 套内核 VM。
- `dist/gui-cli-intel-hwp-requests-fb09aea/`：33 个安装包、精确源码、保留扩展源码及 SHA256。

原版全部功能及真机验收仍未完成，见[还原清单](recovery-status.md)。以下保留历史记录。
<!-- /intel-hwp-requests-fb09aea -->

<!-- intel-ddrio-3e25134 -->
2026-10-13：最新验证生产提交 `3e25134`，GUI / CLI 同步增加 **DDRIO 低功耗时序与配置**。
Intel B7/A700 内存读取现为 19 寄存器 / 68 字段，v4 快照兼容 v1/v2/v3。

- [整批交付与验证](intel-ddrio-validation.md)：43/43 云端任务通过，11 个 Linux 目标，包含 EL7。
- 每目标 CLI 26 CTest / 885 份 JSON，GUI 149 项；核心各 311 场景组，12 套内核 VM。
- `dist/gui-cli-intel-ddrio-3e25134/`：33 个安装包、精确源码、保留扩展源码及校验表。

原版全部功能及真机验收仍未完成，剩余部分见[还原清单](recovery-status.md)。以下保留历史记录。
<!-- /intel-ddrio-3e25134 -->

<!-- intel-telemetry-39dc2e5 -->
2026-10-13：最新验证生产提交 `39dc2e5`，GUI / CLI 同步补齐 **BCLK 自适应电压、B7 PL4 峰值功率、Intel 能量计数及 HWP 能力/历史**。

- [本批交付与适用范围](intel-telemetry-validation.md)：43/43 云端任务通过；11 个 Linux 目标，含 EL7。
- 各目标 CLI 26 CTest / 873 份 JSON，GUI 147 项回归；共同核心各 24 CTest / 308 场景组；12 套内核 VM。
- `dist/gui-cli-intel-telemetry-39dc2e5/`：33 个安装包、精确源码、保留扩展的用户源码与 SHA256。

原版全部功能仍未完成；ICCmax/VR、部分 AMD/主板控制及真机验收仍见[还原清单](recovery-status.md)。以下保留此前记录。
<!-- /intel-telemetry-39dc2e5 -->

<!-- el7-recovery-bc30c4f -->
2026-10-13：本批已验证提交 `bc30c4f`，新增 **EL7（Oracle Linux 7.9 x86_64）**，并同步恢复 GUI / CLI 的 AVX2 偏移、TCC 温控、限频原因与历史清除、最大非睿频倍率和封装热事件。

- [EL7 安装与范围](el7-port.md)、[整批验证交付](el7-recovery-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38335611258) 4/4：各 22 CTest、291 场景组。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38335611273) 13/13：11 目标各 24 CTest、794 份 JSON、32 场景组。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38335611277) 26/26：11 目标及两个 Qt 基线各 135 项 GUI 测试，12 套匹配内核 VM。
- `dist/gui-cli-el7-recovery-bc30c4f/`：33 个安装包、固定提交源码和 SHA256。

ICCmax/VR 供电域、增强 TVB/Vmax、部分 AMD 与主板调参仍在恢复；[ICCmax 新证据](intel-iccmax-research.md)没有计作已开放功能。真机调参和 Secure Boot 尚未验收。以下为历史记录。
<!-- /el7-recovery-bc30c4f -->

<!-- intel-energy-61a0494 -->
2026-10-13：最新验证生产提交 `61a0494`，GUI / CLI 同步恢复 **Intel 节能睿频与 Race to Halt**。
B7 裸机；两项独立启用/禁用，完整旧值检查、保留其它位、完整读回。

- [实现范围](intel-energy.md)、[验证交付](intel-energy-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38323413941) 4/4，各 19 CTest、268 场景组。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38323414012) 12/12，十目标各 21 CTest、657 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38323413900) 23/23，十目标各 115 Qt 测试、11 套内核 VM。
- `dist/gui-cli-intel-energy-61a0494/`：30 个安装包、源码及 SHA256。

增强 TVB、Vmax、逐物理核心表及其它原版缺口和真机验收仍未全部完成。以下保留历史记录。
<!-- /intel-energy-61a0494 -->

<!-- intel-ring-c6e9599 -->
2026-10-12：最新验证生产提交 `c6e9599`，GUI / CLI 同步恢复 **Intel Ring DownBin**。
B7 裸机；独立启用/禁用，含锁、旧值和完整回读检查，保留 TVB / Vmax 等其它位。

- [实现范围](intel-ring-downbin.md)、[验证交付](intel-ring-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38258982087) 4/4，各 18 CTest、256 场景组。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38258988264) 12/12，十目标各 20 CTest、585 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38258946852) 23/23，十目标各 109 Qt 测试、11 套内核 VM。
- `dist/gui-cli-intel-ring-c6e9599/`：30 个安装包、源码及 SHA256。

Vmax、逐物理核心表、其它原版缺口及真机验收仍未全部完成。以下保留历史记录。
<!-- /intel-ring-c6e9599 -->

<!-- intel-tvb-edit-494b8f0 -->
2026-10-12：最新验证生产提交 `494b8f0`，GUI / CLI 同步恢复 **Intel TVB 分档单字段编辑**。
B7 裸机；温度 A/B、降倍率 A/B，保守范围内单项设置，含旧值核对和完整读回。

- [实现范围](intel-tvb-table-edit.md)、[验证交付](intel-tvb-edit-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38238262625) 4/4，各 18 CTest、255 场景组。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38238267459) 12/12，十目标各 20 CTest、564 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38238260581) 23/23，十目标各 108 Qt 测试、11 套内核 VM。
- `dist/gui-cli-intel-tvb-edit-494b8f0/`：30 个安装包、源码及 SHA256。

逐物理核心表、其它原版缺口及真机验收仍未全部完成。以下保留历史记录。

<!-- intel-tvb-table-aca1652 -->
2026-10-12：最新验证生产提交 `aca1652`，GUI / CLI 同步恢复 **TVB 温度与降倍率分档查询**。
限定 Intel 06_B7 裸机；支持单项或八项候选扫描，显示两组温度、降倍率及逐项错误。

- [实现范围](intel-tvb-table.md)、[验证交付](intel-tvb-table-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38225310065) 4/4，各 244 场景组；含 8 组新表查询。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38225315230) 12/12，十目标各 19 CTest、520 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38225308264) 23/23，十目标各 102 Qt 测试、11 套内核 VM。
- `dist/gui-cli-intel-tvb-table-aca1652/`：30 个安装包、源码及 SHA256。

分档写入、逐物理核心表、其它原版功能及目标真机验收仍未全部完成。以下保留历史记录。

<!-- intel-tvb-743c40f -->
2026-10-12：最新验证生产提交 `743c40f`，GUI / CLI 同步恢复 **TVB 高温倍频裁剪与电压优化开关**。
限定 Intel 06_B7 裸机；检查锁、旧配置、错误码和完整回读，保留其它位。

- [实现范围](intel-tvb.md)、[验证交付](intel-tvb-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38219382818) 4/4，各 236 场景组；含 10 组 TVB。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38219387307) 12/12，十目标各 18 CTest、493 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38219380980) 23/23，十目标各 98 Qt 测试、11 套内核 VM。
- `dist/gui-cli-intel-tvb-743c40f/`：30 个安装包、源码及 SHA256。

TVB 分档表、其它原版功能及目标真机验收仍未全部完成。以下保留历史记录。

<!-- intel-refresh-97c1b22 -->
2026-10-12：最新验证生产提交 `97c1b22`，GUI / CLI 同步增加 **Intel 刷新、自刷新与 ZQ 参数**。
限定 B7/A700，18 寄存器 / 57 字段；按类型显示别名及单位，兼容旧 v1/v2 快照。

- [实现范围](intel-memory-refresh.md)、[验证交付](intel-refresh-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38208752141) 4/4，各 226 场景组；23 组 Intel 内存及内存安全检查通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38208752189) 12/12，十目标各 17 CTest、462 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38208752202) 23/23，十目标各 93 Qt 测试、11 套内核 VM。
- `dist/gui-cli-intel-refresh-97c1b22/`：30 个安装包、源码及 SHA256。

其它原版功能及目标真机验收仍未全部完成。以下保留历史记录。

<!-- intel-clock-b3a40d7 -->
2026-10-12：最新验证生产提交 `b3a40d7`，GUI / CLI 同步新增 **Intel BCLK 与最后一次 MRC 请求**。
限定 B7/A700，三个共享 PCU 寄存器和独立快照；历史训练请求不代表实时内存频率。

- [实现范围](intel-clock.md)、[验证交付](intel-clock-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38200818742) 4/4，各 221 场景组；12 组 Intel 时钟及内存安全检查通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38200822292) 12/12，十目标各 17 CTest、450 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38200800678) 23/23，十目标各 91 Qt 测试、11 套内核 VM。
- `dist/gui-cli-intel-clock-b3a40d7/`：30 个安装包、源码及 SHA256。

其它原版功能及目标真机验收仍未全部完成。以下保留历史记录。

<!-- intel-extended-ec6077e -->
2026-10-12：最新验证生产提交 `ec6077e`，GUI / CLI 同步补充 **Intel 各 Rank RTL 与掉电时序**。
限定 B7/A700，扩展为 14 寄存器 / 43 字段，按字段保留时钟单位，兼容 v1 快照。

- [实现范围](intel-memory-extended.md)、[验证交付](intel-extended-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38185638950) 4/4，各 209 场景组；18 组 Intel 内存及内存安全检查通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38185638958) 12/12，十目标各 16 CTest、430 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38185638884) 23/23，十目标各 86 Qt 测试、11 套内核 VM。
- `dist/gui-cli-intel-extended-ec6077e/`：30 个安装包、源码及 SHA256。

其它原版功能及目标真机验收仍未全部完成。以下保留历史记录。

<!-- intel-memory-001c804 -->
2026-10-12：最新验证生产提交 `001c804`，GUI / CLI 同步新增 **Intel Raptor Lake-S 内存时序读取与快照**。
限定 B7/A700，读取 30 字段；核对空通道、两次采样和 Gear 状态，支持两端离线快照互通。

- [实现范围](intel-memory.md)、[验证交付](intel-memory-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38148549524) 4/4，各 205 场景组；SPD / PM / UMC / Intel 内存检查通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38148554697) 12/12，十目标各 16 CTest、422 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38148404619) 23/23，十目标各 84 Qt 测试、11 套内核 VM。
- `dist/gui-cli-intel-memory-001c804/`：30 个安装包、源码及 SHA256。

其它原版功能及目标真机验收仍未全部完成。以下保留历史记录。

<!-- ddr4-asymmetric-57924bb -->
2026-10-11：最新验证生产提交 `57924bb`，GUI / CLI 同步完成已确认的 **DDR4 非对称容量**：
SDP/DDP rank 分配、离散密度等级与两组 3DS 层数分别计算，显示容量分项和合计。

- [解码范围](ddr4-asymmetric.md)、[验证交付](ddr4-asymmetric-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38143970745) 4/4，各 191 场景组；SPD / PM / UMC 内存检查通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38143970568) 12/12，十目标各 15 CTest、402 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38143970549) 23/23，十目标各 79 Qt 测试、11 套内核 VM。
- `dist/gui-cli-ddr4-asymmetric-57924bb/`：30 个安装包、源码及 SHA256。

其它原版功能及目标真机验收仍未全部完成。以下保留历史记录。

<!-- mixed-turbo-6433918 -->
2026-10-11：最新验证生产提交 `6433918`，GUI / CLI 同步完成 **Intel 中间组活动核心阈值编辑**
和 **DDR5 混合 rank 容量分项**。保留末组阈值和全部倍率；两组内存分别使用自身位宽和堆叠层数。

- [阈值规则](turbo-thresholds.md)、[混合内存](spd-asymmetric.md)、[验证交付](mixed-turbo-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38140350467) 4/4，各 185 场景组；SPD / PM / UMC 内存检查通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38140353378) 12/12，十目标各 15 CTest、392 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38140349232) 23/23，十目标各 77 Qt 测试、11 套内核 VM。
- `dist/gui-cli-mixed-turbo-6433918/`：30 个安装包、源码及 SHA256 校验文件。

原版全部功能及目标真机验收尚未完成。以下保留历史记录。

<!-- amd-pm-62e7bd8 -->
2026-10-11：最新验证生产提交 `62e7bd8`，GUI / CLI 同步新增 **AMD PM 遥测与快照互通**。
八个精确版本、24 项公共字段；支持原始表和 JSON 离线导入，并可读取已有兼容驱动。

- [实现说明](amd-pm-recovery.md)、[功能对照](frontend-progress.md)、[验证交付](amd-pm-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38135506440) 4/4，各 173 场景组；PM / SPD / UMC 内存检查通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38135503372) 12/12，十目标各 15 CTest、362 份 JSON。
- [GUI / 驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38135499975) 23/23，十目标各 73 Qt 测试、11 套内核 VM。
- `dist/gui-cli-amd-pm-62e7bd8/`：30 个安装包、源码及 SHA256 校验文件。

完整 PM 表、原生传输、其余调参功能及真机验收尚未完成。以下保留历史记录。

<!-- spd-user-enhanced-75c5c8b -->
2026-10-11：最新验证生产提交 `75c5c8b`，GUI / CLI 同步增加 **XMP 3.0 用户槽读取与 EXPO 1.0 增强时序存储值**。
独立检查捕获状态和 CRC，支持有效数据的零 CRC；用户槽与增强功能的启用状态仍为未知。

- [实现说明](spd-user-enhanced.md)、[功能对照](frontend-progress.md)、[验证交付](spd-user-enhanced-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38130003195) 4/4，各 154 场景组；SPD/UMC 内存检查通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38130005949) 12/12，十目标各 14 CTest、342 份 JSON。
- [GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38130002165) 23/23，十目标各 68 Qt 测试、11 套内核 VM。
- `dist/gui-cli-spd-user-enhanced-75c5c8b/`：30 个安装包、源码及 SHA256 校验文件。
- [AMD PM 表后续研究](amd-pm-table-followup.md)固定八个版本和部分字段，尚未接入实时读取。

原版全部功能与真机调参验收尚未完成。以下保留历史记录。

<!-- spd-profile-geometry-6f544e6 -->
2026-10-11：最新验证生产提交 `6f544e6`，GUI / CLI 同步补齐 **XMP 2.0 CAS/推荐 DIMM 数、对称堆叠容量与 DDR5 3DS 刷新要求**。
同时修正 DDR5 四/八子通道计数，并按基础/公共区修订版判断可解释的组织字段。

- [实现说明](spd-profile-geometry.md)、[功能对照](frontend-progress.md)、[验证交付](spd-profile-geometry-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38125934367) 4/4，各 145 场景组；SPD / UMC 内存检查通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38125934384) 12/12，十目标各 14 CTest、327 份 JSON。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38125934404) 23/23，十目标各 66 Qt 测试、11 套内核 VM。
- `dist/gui-cli-spd-profile-geometry-6f544e6/`：30 个安装包、源码及 SHA256 校验文件。

原版全部功能与真机调参验收尚未完成。以下保留历史记录。

<!-- spd-base-timings-88530a9 -->
2026-10-11：最新验证生产提交 `88530a9`，GUI 与 CLI 同步补充 **DDR4 写延迟和 DDR5 基础次级时序**。
DDR4 新增 3 项；DDR5 新增 8 对 ps / nCK 要求，SPD 1.2 起再增加 3 对，按基础修订版判断。
这些是存储要求，不表示当前训练参数，尚未应用或写入配置。

- [实现说明](spd-base-timings.md)、[功能对照](frontend-progress.md)、[验证交付](spd-base-timings-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38123233835) 4/4，各 12 CTest / 137 场景组，SPD 与 UMC 的 ASan/UBSan 通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38123233886) 12/12，十目标各 14 CTest、313 份 JSON 报告。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38123233832) 23/23，十目标各 64 Qt 测试、11 套内核 VM。
- `dist/gui-cli-spd-base-timings-88530a9/`：10 GUI + 10 CLI + 10 可选 DKMS 包、源码与 SHA256SUMS。

原版全部功能仍未还原；目标真机调参和稳定性未验收。以下保留历史记录。

<!-- spd-cas-6aca371 -->
2026-10-11：最新验证生产提交 `6aca371`，GUI 与 CLI 同步新增 **SPD CAS 支持列表与 XMP 3.0 命令率**。
读取 DDR4/DDR5 基础 CAS 和三组 XMP 3.0 CAS/命令率；保留原始字节、未知代码及校验状态。
这些是档案要求，不表示当前训练参数，尚未应用或写入档案。

- [实现说明](spd-cas-recovery.md)、[功能对照](frontend-progress.md)、[验证交付](spd-cas-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38121792862) 4/4，各 12 CTest / 131 场景组，SPD 与 UMC 的 ASan/UBSan 通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38121792949) 12/12，十目标各 14 CTest、301 份 JSON 报告。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38121792834) 23/23，十目标各 63 Qt 测试、11 套内核 VM。
- `dist/gui-cli-spd-cas-6aca371/`：10 GUI + 10 CLI + 10 可选 DKMS 包、源码与 SHA256SUMS。

原版全部功能仍未还原；目标真机调参和稳定性未验收。以下保留历史记录。

<!-- xmp-secondary-84f21bc -->
2026-10-11：最新验证生产提交 `84f21bc`，GUI 与 CLI 同步新增 **DDR5 XMP 3.0 次级时序与周期下限**。
三组厂家档案各追加 8 对 ps / nCK 要求值；保留 CRC、独立启用及异常隔离。
档案值不表示当前训练结果，尚未应用或写入档案。

- [实现说明](ddr5-xmp-recovery.md)、[功能对照](frontend-progress.md)、[验证交付](xmp-secondary-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38100545606) 4/4，各 12 CTest / 126 场景组，SPD 与 UMC 的 ASan/UBSan 通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38100545582) 12/12，十目标各 14 CTest、293 份 JSON 报告。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38100545584) 23/23，十目标各 62 Qt 测试、11 套内核 VM。
- `dist/gui-cli-xmp-secondary-84f21bc/`：10 GUI + 10 CLI + 10 可选 DKMS 包、源码与 SHA256SUMS。

原版全部功能仍未还原；目标真机调参和稳定性未验收。以下保留历史记录。

<!-- ddr4-xmp-b1b9adf -->
2026-10-11：最新验证生产提交 `b1b9adf`，GUI 与 CLI 同步新增 **DDR4 XMP 2.0 档案读取**。
两组档案的电压、12 项时序、独立启用/时间基准、有符号修正和异常隔离已接通。
XMP 2.0 无扩展 CRC，界面与 JSON 明确标注；未应用或写入档案。

- [实现说明](ddr4-xmp-recovery.md)、[功能对照](frontend-progress.md)、[验证交付](ddr4-xmp-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38099021180) 4/4，各 12 CTest / 122 场景组，SPD 与 UMC 的 ASan/UBSan 通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38099021189) 12/12，十目标各 14 CTest、288 份 JSON 报告。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38099021214) 23/23，十目标各 61 Qt 测试、11 套内核 VM。
- `dist/gui-cli-ddr4-xmp-b1b9adf/`：10 GUI + 10 CLI + 10 可选 DKMS 包、源码与 SHA256SUMS。

原版全部功能仍未还原；目标真机调参和稳定性未验收。以下保留历史记录。

<!-- ddr5-expo-e4cb81b -->
2026-10-10：最新验证生产提交 `e4cb81b`，GUI 与 CLI 同步新增 **DDR5 EXPO 1.0 基础档案读取**。
两组档案的三项电压、十项时序、独立启用状态及整块 CRC 已接通；XMP/EXPO 错误分区保留。
档案值不代表当前训练值；没有 SPD 写入或配置应用。

- [实现说明](ddr5-expo-recovery.md)、[功能对照](frontend-progress.md)、[验证交付](ddr5-expo-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38056197597) 4/4，各 12 CTest / 116 场景组，SPD 与 UMC 的 ASan/UBSan 通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38056197668) 12/12，十目标各 14 CTest、278 份 JSON 报告。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38056197685) 23/23，十目标各 60 Qt 测试、11 套内核 VM。
- `dist/gui-cli-ddr5-expo-e4cb81b/`：10 GUI + 10 CLI + 10 可选 DKMS 包、源码与 SHA256SUMS。

原版全部功能仍未还原；目标真机调参和稳定性未验收。以下保留历史记录。

<!-- ddr5-xmp-4932f1b -->
2026-10-10：最新验证生产提交 `4932f1b`，GUI 与 CLI 同步新增 **DDR5 XMP 3.0 厂家档案读取**。
显示三个档案的名称、电压和原始时序，分别检查头/档案 CRC，识别 EXPO 重叠区域。
档案值不代表当前训练值；没有 SPD 写入或配置应用。

- [实现说明](ddr5-xmp-recovery.md)、[功能对照](frontend-progress.md)、[验证交付](ddr5-xmp-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38048131383) 4/4，各 12 CTest / 111 场景组，新增 SPD ASan/UBSan 检查通过。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38048131391) 12/12，十目标各 14 CTest、268 份 JSON 报告。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38048131414) 23/23，十目标各 59 Qt 测试、11 套内核 VM。
- `dist/gui-cli-ddr5-xmp-4932f1b/`：10 个 GUI + 10 个 CLI + 10 个可选 DKMS 包、源码与 SHA256SUMS。

原版全部功能仍未还原；目标真机调参与稳定性尚未验收。以下保留此前记录。

<!-- intel-uncore-94b0655 -->
2026-10-10：最新验证生产提交 `94b0655`，GUI 与 CLI 同步新增 **Intel Ring/LLC 倍率范围**。
限定 Raptor Lake-S B7、Sapphire Rapids 8F；最小、最大倍率一起提交，保留其它位，检查旧值并完整读回。
相同值不重复写入，未测量实际频率或调参稳定性。

- [实现说明](intel-uncore-recovery.md)、[功能对照](frontend-progress.md)、[验证交付](intel-uncore-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38044299378) 4/4，各 11 CTest / 105 场景组。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38044299343) 12/12，十目标各 13 CTest、259 份模拟 JSON 报告。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38044299384) 23/23，十目标各 57 Qt 测试、11 套内核 VM。
- `dist/gui-cli-intel-uncore-94b0655/`：10 个 GUI + 10 个 CLI + 10 个可选 DKMS 包、源码与 SHA256SUMS。

原版全部功能仍未还原；目标真机调参与稳定性尚未验收。以下保留此前记录。

<!-- umc-offline-672422a -->
2026-10-10：最新验证生产提交 `672422a`，GUI 与 CLI 同步新增 **UMC 离线快照导入与比较**。
GUI 保存的快照可以在 CLI 解码；两端共用 212 字段比较，区分字段值、原始字变化与数据缺失。
无需硬件访问，支持部分离线快照；文件身份和物理通道对应关系仍未经验证。

- [使用说明](umc-offline.md)、[功能对照](frontend-progress.md)、[验证交付](umc-offline-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38039881978) 4/4，各 10 CTest / 98 场景组，另有 ASan/UBSan 检查。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38039885515) 12/12，十目标各 12 CTest、230 份模拟 JSON 报告及离线实际进程检查。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38039881391) 23/23，十目标各 54 Qt 测试、11 套内核 VM。
- `dist/gui-cli-umc-offline-672422a/`：10 个 GUI + 10 个 CLI + 10 个可选 DKMS 包、源码与 SHA256SUMS。

原版全部功能仍未还原；目标真机调参与稳定性尚未验收。以下保留此前记录。

<!-- intel-vf-edit-32c89ae -->
2026-10-10：最新验证生产提交 `32c89ae`，GUI 与 CLI 同时新增 **Intel V/F 单点偏移设置**。
支持 B7 client 的 core/cache，明确选择单点；提交前核对配置，提交后复核完整点值与上下文。
只在锁和配置条件允许时开放，不自动改变全域电压或 per-core override。

- [实现及来源](intel-vf-write-recovery.md)、[功能对照](frontend-progress.md)、[验证与交付](intel-vf-edit-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38032688225) 4/4，各 9 CTest / 90 场景组。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38032688257) 12/12，十目标各 11 CTest、220 份 JSON。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38032688308) 23/23，十目标各 51 Qt 测试、11 套内核 VM。
- `dist/gui-cli-vf-edit-32c89ae/`：10 个 GUI + 10 个 CLI + 10 个可选 DKMS 包、对应源码与 SHA256SUMS。

仍有其它型号及功能缺口；未进行目标真机调参或稳定性验收。以下保留此前记录。

<!-- intel-turbo-e43bad7 -->
2026-10-10：最新验证生产提交 `e43bad7`，GUI 与 CLI 同时新增 **Intel P/E 睿频分组**。
读取八组倍率和活动核心数量阈值，支持选定组倍率设置、旧值检查与完整读回；
当前限定 family 6/model B7，保留核心数量阈值，不视为逐物理核心设置。

- [实现说明](intel-turbo-recovery.md)、[功能对照](frontend-progress.md)、[验证及交付](intel-turbo-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38028784706) 4/4，各 8 CTest / 81 场景组。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38028751967) 12/12，十目标各 10 CTest、180 份 JSON 验证。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38028751963) 23/23，十目标各 47 Qt 测试、11 套内核 VM。
- `dist/gui-cli-turbo-e43bad7/`：10 个 GUI + 10 个 CLI + 10 个可选 DKMS 包、对应源码和 SHA256SUMS。

原版全部功能与四台真机验收仍未完成；驱动/HAL/ABI 未改，模拟测试不等于硬件调参验收。
以下保留此前记录。

<!-- controls-register-c0f97cc -->
2026-10-10：最新验证生产提交 `c0f97cc`，GUI 与 CLI 同步更新。
新增 **HWP 活动窗口**，全部 13 项 RAPL/HWP 设置检查完整配置读回；
CLI 补齐原始 MSR/MMIO/PCI 读写，GUI 可离线导入 CLI 的 UMC 报告并重算 212 字段。

- [实现说明](control-register-recovery.md)、[功能对照](frontend-progress.md)、[验证及交付](control-register-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38023681945) 4/4，各 7 CTest / 72 场景组。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38023680671) 12/12，十目标各 9 CTest、147 份 JSON 验证。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38023680720) 23/23，十目标各 43 Qt 测试、11 套内核 VM。
- `dist/gui-cli-controls-c0f97cc/`：10 个 GUI + 10 个 CLI + 10 个可选 DKMS 包、对应源码和 SHA256SUMS。

AMD 写入协议的[交叉核对](amd-shimada-crosscheck.md)另有记录。原版全部功能与四台真机验收仍未完成；
驱动/HAL/ABI 未改，模拟测试不等于硬件调参验收。以下保留此前记录。

<!-- intel-voltage-452f594 -->
2026-10-10：GUI 与独立 CLI 同时新增 **Intel 目标电压 + Adaptive/Override 模式设置**，验证生产提交 `452f594`。
沿用 Raptor Lake-S B7 的 core/cache 配置，明确选择单一域，保留 offset 与倍率；
旧值检查、固件状态和完整回读一致后才显示验证成功。目标配置不代表实测电压。

- [实现与研究](intel-voltage-recovery.md)、[GUI/CLI 功能对照](frontend-progress.md)、[验证及交付](intel-voltage-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38020601340) 4/4；各 7 CTest / 67 场景组。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38020601346) 12/12；十目标各 9 CTest，91 份 JSON 验证。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38020601328) 23/23；十目标各 38 Qt 测试、11 套内核 VM。
- `dist/gui-cli-voltage-452f594/`：10 个 GUI + 10 个 CLI + 10 个可选 DKMS 包、对应源码与 SHA256SUMS。

驱动/HAL/ABI 未改；VF 点写入、Intel server 电压域及四台目标真机验收仍未完成。以下保留此前记录。

<!-- intel-vf-544f0b6 -->
2026-10-10：GUI 与独立 CLI 同时新增 **Intel V/F 点查询**，验证生产提交 `544f0b6`。
支持现有 Raptor Lake-S B7 profile 的 core/cache 单点或 1..15 候选点读取，显示配置倍率、offset、
原始数据与逐点错误；未开放 V/F 写入、逐核 override 或 Xeon server 配置。

- [实现与研究](intel-vf-recovery.md)、[GUI/CLI 功能对照](frontend-progress.md)、[验证及交付](intel-vf-validation.md)。
- [共同核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38018798924) 4/4；各 7 CTest / 62 场景组。
- [CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38018796517) 12/12；十目标各 9 CTest，65 份 JSON 输出验证。
- [Linux GUI/驱动](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/38018795844) 23/23；十目标各 35 Qt 测试、11 套内核 VM。
- `dist/gui-cli-vf-544f0b6/`：10 个 GUI + 10 个 CLI + 10 个可选 DKMS 包、对应源码与 SHA256SUMS。

驱动/HAL/ABI 未改；四台真机尚未验收。以下保留此前记录。

<!-- headless-cli-b2ef0a3 -->
2026-10-10 无界面入口已增加：`octool-cli`，验证源码 `b2ef0a3`。
它复用本页已有的核心功能边界，提供 SSH/终端操作和 JSON 输出，不新增未还原的硬件语义。
主板/传感器/SPD 读取移入 GUI、CLI 共用的无 Qt 实现。
[使用说明](headless-cli.md)、[验证记录](headless-cli-validation.md)：十个发行版各 9 CTest，独立 CLI 安装/运行/卸载重装通过，既有 Linux 23/23 回归通过。
PStates 写入、曲线写入、Intel server VF/fabric、板级专用控制等缺口及四台真机验收仍保留。

以下保留此前记录。

`06b477c` 是此前 [Shimada 原始曲线查询](amd-curve-query-recovery.md)的历史版本，
[当时验证](validation/amd-curve-recovery-ci-06b477c.json)为核心 4/4、Linux 23/23。
最新生产版本以本页顶部为准，下表按最新功能范围汇总。
原版全部功能仍未完成。安装兼容、自动化回归、原指令研究和真实硬件验收分别记录，
没有能代表四大模块全部功能的可靠百分比；212 个 UMC 字段也不是整个软件的功能分母。

| 用户要求的模块 | 已接入可编译程序 | 尚未还原的部分 |
|---|---|---|
| AMD PStates | 17h/19h/1Ah 按逻辑 CPU 采样 P0–P7、范围/能力检查、带小数的配置频率、64 位原值、FID/DFS；1Ah 9 位 VID，旧布局低 VID 字节及独立 bit 32；Idd 编码与明确错误状态；[五个明确型号](amd-pstates-electrical.md)的 SVI2/SVI3 VID 电压与预期单核电流，含关闭/保留编码及虚拟化门控 | 其它型号 mV/A 换算；满足跨核/跨 coherent fabric 一致性的设置 |
| Intel Controls | RAPL、HWP 含活动窗口，原有设置完整读回；另按能力提供五项 HWP 包级设置，B7 在全部相应能力具备时最多 19 项；HWP 封装请求、PECI 覆盖、选择标志、通知及新增历史，含本地编辑的外部覆盖/极性核验；温度；Raptor Lake-S core/cache offset、最大 OC ratio、目标电压与 Adaptive/Override；VF 点查询及受条件限制的单点 offset；P/E 睿频分组读取、单组倍率及中间组活动核心阈值设置；B7/8F Ring/LLC 最小、最大倍率范围；B7/A700 报告 BCLK 与历史 MRC 请求；B7 TVB 高温倍频裁剪、电压优化与 Ring DownBin 开关、活动 P 核候选表的两组温度 / 降倍率查询及保守范围单字段设置；B7 节能睿频 / Race to Halt 独立设置与完整回读；B7 BCLK 自适应电压开关；B7 封装/PP0 与 8F/CF 封装/DRAM 能量计数、单位/回绕范围及 HWP 四项能力/两项历史；B7 PL4 功率限制与完整回读；B7 AVX2 偏移、11 组限频原因及选择性历史清除；B7/8F/CF TCC 偏移、默认阈值/核心与封装温度、最大非睿频倍率、6 对封装热事件；[限定 Alder Lake 的共享 IA ICCmax](intel-iccmax.md)读取与单值设置 | 其它型号/供电轨 ICCmax、unlimited 模式语义与切换、Vmax/增强 TVB；W790/W890 电压域；其它型号 VF、逐物理核心 override、末组阈值/组数量重建、TVB 完整写入范围 / 逐物理核心表与其它型号控制、VID rank/SP、fabric/BCLK 写入和其它型号时钟信息 |
| AMD 调参 | 三套独立 BIOS SMUIO；Shimada BIOS 命令和参数准备；[Scalar 读写与精确回读](amd-pbo-scalar.md)、[Fmax 版本限定回读、旧值比较及写后校验](amd-fmax-readback.md)和 [Granite Ridge SMU 98.84.0 Fmax 读写回读](amd-granite-fmax.md)、[PPT/TDC/EDC/温度单项设置](amd-pbo-limits.md)；[手动 OC 模式位验证及全核/明确单核/CCD 选核频率设置](amd-manual-oc.md)，频率只有命令确认；CPUID 稀疏拓扑；原始曲线查询及 [1Ah/08h 逐核 / CCD 选核曲线设置](amd-curve-settings.md)，旧值比较和逐核回读；[Shimada 全核 CO 设置](amd-curve-all.md)，显式全核范围与完整能力比较，仅命令确认；[LN2 状态 / 逐核性能原始字查询](amd-pbo-queries.md)，性能字无单位或物理核心映射；PM 八个版本共 532–2730 个存储字段，包括 [已核实边界的 18 行 core / 13 行 CCD](amd-pm-core-ccd.md)、 [公共功耗/策略](amd-pm-package.md)、[链路/片内时钟](amd-pm-fabric.md)、[GMI/DIMM/PCIe 数组](amd-pm-arrays.md)，已有驱动读取、[Shimada 原生 PM 采集](amd-pm-native.md)及 GUI/CLI 快照互通（部分字段单位/策略状态/物理目标未核实） | CPUID 与固件目标 ID 对应；其它 AMD 平台曲线/Curve Shaper、其它 MP1/PBO 命令、实际频率/限制回读、rails 写入及动态内存/EC 策略、逐核/CCD PM 标签/单位/有效掩码/物理映射、其它平台的原生传输、profiles/hotkeys、真机验收 |
| 内存与主板 | DMI/BIOS、内核传感器、绑定驱动的 SPD、DDR4/5 基础 CRC/组织/时序/CAS 支持列表，含 DDR4 写延迟、DDR5 次级时序及 1.2 新增字段；DDR4 XMP 2.0 两组电压/时序、独立时间基准、限定 CAS/推荐 DIMM 数及无扩展 CRC 状态；对称堆叠容量、DDR4 已确认布局及 DDR5 混合 rank 分项、DDR5 子通道/3DS 刷新要求；DDR5 XMP 3.0 厂家档案名称、电压、基础与 8 项次级时序/独立周期下限、CAS/命令率及逐区 CRC；EXPO 1.0 两组基础档案、增强时序存储字及整块 CRC；XMP 3.0 两个用户槽独立检查/校验与解码；AMD UMC 212 字段、GUI/CLI 快照双向离线导入及同 bank/slot 比较；限定 B7/A700 的 Intel 内存控制器 83 字段（含有效 rank RTL、掉电、刷新、自刷新、ZQ、DDRIO、ODT 矩阵、写数据延迟配置及 DDR4 MPR 温度等级/刷新要求）、双次一致读与 GUI/CLI v1–v6 快照 | EXPO 增强启用语义 / 1.1 / 用户档案；XMP 用户槽启用与写入；XMP 3.0 推荐 DIMM 数；其余 DDR4 非对称 Rank 布局；UMC 各型号物理单位/通道标签；DDR5 温度映射与实时采样；其它 Intel 型号 RTL、剩余时序/IOL、实时内存频率及特殊 Gear 换算；PMIC/VRM/EC/时钟芯片和训练写入 |

入口与代码：[平台控制](platform-controls.md)、[Intel offset](intel-oc-recovery.md)、
[UMC](amd-umc-recovery.md)、[AMD 拓扑与 PStates](amd-topology-recovery.md)。
安装包与精确源码/验证链接统一见[产物记录](artifacts.md)。

## 已确定的剩余障碍

PStates 原设置入口遗漏第 9 位 VID，并把返回的 64 位 processor mask 截为 32 位。
AMD PPR 对 VID 和其它字段又规定了不同的跨核范围，Model 02h 手册不能认证 9995WX 的全部行为。
现有证据无法把原电压公式和单核设置循环直接视为正确的新实现。

Intel client offset 与最大 OC ratio 的数据布局和接口已经形成限定实现；GNR 的 13 位目标选择器来自另一个对象表，
NVL 也有独立按核心表。缺少的是这些表的完整目标绑定与相应固件命令契约，不能由 W790/W890 板名填出。
原 VF 操作会连带改变 per-core override；当前单点设置保留模式并核对上下文，逐物理核心模式仍未恢复。
[ICCmax/VR 新研究](intel-iccmax-research.md)另固定了 10/11 位协议差异、旧快捷设置的 MSR 601 副作用和供电拓扑字段；完成 2,863 次离线原指令回放，后续固定公开资料已支持限定 Alder Lake 的 IA 字段设置，其它型号/供电轨仍待确认。PL4 已按独立的功率限制协议实现，未把它混作 ICCmax。

AMD [六字段完整槽实验](amd-limits-recovery.md)确认大多数字段走 MP1，FIT 的一部分路径才走 BIOS。
原乘法会回绕、部分消息重用、失败仍提示 Applied；六个入口标签和第二个对象标志已由原 UI/构造指令补齐，
仍需要完成 MP1 隐含写入、参数语义和返回校验；[曲线查询](amd-curve-query-recovery.md)已有原指令实验与独立实现；[目标列表和设置入口](amd-curve-target-mapping.md)的静态追踪进一步区分了 PM 表编号与物理核心。
把同名 BIOS 命令换上这些输入单位，并不足以还原原硬件行为。
[Shimada 外部实现交叉核对](amd-shimada-crosscheck.md)进一步记录了 setter 访问端口、
PBO 命令表与型号支持差异。固定 Shimada 公开协议已支持上述有限 Scalar、限制与手动 OC 实现；其它平台及剩余写入契约仍待验证。
[本轮 REA 与原指令实验](amd-manual-oc-research.md)另确认原单核编号除 8/余 7 混用和 fast 编号下溢；新接口不沿用该平坦编号换算。

内存与主板寄存器依赖内存代际、通道/插槽路由、芯片 ID 和固件状态；当前 UMC 先按原编码显示。
板级写入仍缺少各芯片的确认、访问协调及可验证的更新/恢复规则。

作者暂时不能采集 Linux 真机，继续采用原 ELF、Windows 参考和公开资料作离线研究。
本文没有新增采集要求；待已有条件变化时，按[既有真机清单](hardware-acceptance.md)逐平台验收。

## 已验证与未验证的边界

Linux 已建立 Ubuntu 20.04/22.04/24.04/26.04、Debian 11/12/13、Oracle Linux 7.9、Rocky Linux 8/9/10 的构建、
GUI 安装、授权和目标内核 VM 验证；驱动仍为 DKMS 针对实际内核构建的 `.ko`。
Windows/macOS 当前验证独立核心，完整 GUI/硬件后端的目标仍是 Linux。
四台目标机器的寄存器行为、物理电压/温度效果、Secure Boot 登记和真实桌面交互认证尚未验收。

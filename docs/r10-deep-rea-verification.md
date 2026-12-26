# R10 深度逆向工程（REA）、真 Qt5 GUI CI、双端锁步验证与固件深挖总览

日期：2026-12-26（Asia/Tokyo JST）

在 R9 全量 13 域 GUI ↔ CLI 1:1 对齐与预发布 `v2.0.1-r9` 基础上，R10 围绕六条深度离线逆向与工程化主线完成全面深挖与闭环修复（全部无物理主板实机写入，安全红线 100% 保留）：

## 1. 真 Linux Qt5 GUI 测试全量接入 CI（Track 1）

- **13 域独立 Qt5 GUI 测试全量编排**：新增 [`gui/tests/r9_gui_tests.pro`](../gui/tests/r9_gui_tests.pro)（`SUBDIRS` 顶层工程）、[`gui/tests/r9/r9_gui_test_app.pri`](../gui/tests/r9/r9_gui_test_app.pri)、[`gui/tests/r9/support/support.pro`](../gui/tests/r9/support/support.pro) 与 `gui/tests/r9/d01..d13/dXX.pro`、`port/ci/run-r9-gui-tests.sh`（可执行位 `0755`），并在 [`.github/workflows/r9-gui-tests.yml`](../.github/workflows/r9-gui-tests.yml) 接入 **Ubuntu 24.04（Qt 5.15）** 与 **Ubuntu 20.04（Qt 5.12.8 容器）** 双矩阵无头运行（`QT_QPA_PLATFORM=offscreen` + `OCTOOL_SUPPRESS_DIALOGS=1`）。
- **Qt 5.12/5.15 控件与元对象全量审计**：
  - 为 `R9SimpleCurveWidget`（[`gui/r9_common_ui.h`](../gui/r9_common_ui.h)）补齐 `Q_OBJECT` 宏，确保 `qobject_cast<R9SimpleCurveWidget*>` 与 `moc` 元对象完整。
  - 修复 D01/D02 宿主中未检查的 `QMetaObject::invokeMethod` 返回值、`setSuppressDialogs(false)` 对环境变量 `OCTOOL_SUPPRESS_DIALOGS` 的覆盖问题，并为全部 29 处 `QFileDialog` 调用点统一接入静默门禁（无头 CI 永不阻塞）。
  - 补齐 `r9_d06/d09/d11_gui_test.cpp` 缺失 `<QTabWidget>` 头文件及符号比较告警。

## 2. 云端 Ghidra 12.1.4 全量 235 函数语义审计与缺陷闭环（Track 2）

- 新增自动化审计工具 [`analysis/tools/audit-r10-ghidra-corpus.py`](../analysis/tools/audit-r10-ghidra-corpus.py)（支持 CI 安全 `--selftest` 与实库 `--corpus ... --fail-on-open`），对 18 项云端 Ghidra 12.1.4 研究产物（**235/235 函数、148,322 行反编译 C 代码**）与重构 C++ 核心/GUI/CLI 逐行核对。
- **19 项重点差异 100% 闭环（`OPEN=0`, `FIXED=19/19`，6/6 安全红线全通）**，并涵盖各域深挖修复：
  - **D00–D02（总线/VRM/OS 设备）**：`r8DecodeSviCsv` 升级为完整 3 线 AMD SVI3 状态机（`SVC` b2/`SVD` b0/`SVT` b1、501 周期空闲复位、3-bit CRC、Ack/Nack/50000 周期超时）与 41 项寄存器名表；`MB_SMB::acquireController` 补齐 `HOST_BUSY` 轮询与 RAII `ProbeCleanupGuard`；`checkVrm()` 补齐 `MANGO`/`VZEDC` 排除、GNR-SP/ARL/W790/传统 EC-SMB 探测；`LinuxPosixCryoTransport` 与 `R8CryoCoolerController` 修复 `SetPowerLevel (0x1D)` 置后、`TCIFLUSH`+10 次 `0xAA` 重同步与 Linux `TCGETS2`/`TCSETS2`/`BOTHER` 高波特率；`LinuxHardwareBackend` 接通 `readEcBank`/`writeEcBank`；`R8ArcMemoryType` 补齐 `Hbm=0` 与真实 `dlsym` IGCL 绑定；`r8Vrm192cDecodeLinear16Mv` 对齐 ELF `float32` 截断；`qt5LighterColor` 对齐 Qt 5.15 百分度色相量化。
  - **D03–D05（主板 VRM/风扇/工程控制）**：修复 NVL Vcore `targetMv==0`、风扇自动模式下跳过手控 `0x09` 与先写 `0x37` 再开 `0x36`、`FlashEC` 定位第二个 `'-'` 与双偏移 `0xE587`/`0xF436` + 1–3 位版本左补 `'0'`、`Get_AC_LL` 双精度 `mOhm`（修复 `<1.0 mOhm` 截断为 0）、`SlipstreamEC` 扫描 `[0x200F..0x2018]` `"MB"` 标记与无尾 NUL 就地覆写、PECI/SB-RMI/EC-SMBus 时序协议及 `LiveUsbOscTransport` FD 泄漏（`O_CLOEXEC`）。
  - **D06（AMD OC & 实时 SMU）**：将 GUI/CLI 重复且含错的 SMU 适配层统一收敛为共享 `core::R8LiveAmdSmuTransport`（精确 ELF 操作码、`encodeAmdOcVidCode` SVI3/SVI2 编码永不直传原始 mV、8/4 核 `setPerCcxFreqMhz`、`SMU_ARG2..5` 显式清零、精确 MP1 邮箱地址）；修复 `applyAmdPState` `Rdmsr` RMW、`Idd` 与前置 `0xC0010015` b21/b25 锁顺序；修复 `stepSlipGovernor` / `evaluateByCoreStep` 安全 DVFS 升降序（升压先于升频、降频先于降压）与 `[800, 1560] mV` 钳位；补齐 `ClkStretchDetector` 20/20 连续全核窗口、PBO Fmax/Scalar 字段 5–6 及 `applyPerCcxOcTdcThm` Strix Halo 非 GPT 分支精确对齐。
  - **D07–D09（Intel Ctl 1..6、XOC/PM、OCTVB/VF）**：修复 `IntelCtl6BinaryProfile` 原生 `0x18f2` 线格式（`+0x20` `u16*100` 与 SoA 平面布局）及非破坏 RMW 加载；补齐 `IntelCtl5` 192 项完整目录（含 GNR-SP TPMI BDF 与 `MSR 0x610` TAU `[49:55]`）与 `IntelCtl6` 精确 OCMB 位域；修复 `IntelCtl6::onApplySpecificCores` 双斜率 V/F 公式（`-86.7264035` / `1250 mV` 上限，消除 `+66.7 mV` 系统性过压）；修复 `IntelCtl3::onApplyVLimits` 精确 ARL 域 `{0 逐核, 1, 2, 4, 6, 7}`；修复 `IntelCtl6::onApplyFabric` 双 CCD 路由与 `0x1000ff` 掩码、`onApplyNpu` `0x26600` 零 VID 下限、`NvlXoc` `(physId & 0x1fff) << 13` 路由与 CCD 1 Ring 写、`decodeOcmbVid` 截断、`s05EncodeVfOffsetLo32` `+999/+1000 mV`、ARL TRL 0-based 索引与 Core 0 `0x80000024` 写。
  - **D10–D13（DDR5 内存、UI/亲和度、HEDT/BT、I3C 套件）**：修复 `decodePmicVendor` JEP106 映射、`applyEcPmic2` `0x74`/`0x7A` 阶梯、ARL/NVL Gear-2 减半与拆分 `tRDPDEN` 5+5 位域、`DimmFlex` 尾逗号、`DDR5_CKD` 结构化打包；通过 Capstone 反汇编 `_ZN5RCDRW10get_errors` (`0x2a5390`) 实证 `readRcdDfeErrors` 的 8 次 PG2 `RW60` 读取为硬件自增 FIFO（排除假阳性）；修复 `hedt_query` AVX2 `<<5` 与 21 款 X299 SKU 表、`Affinity_Thread2` AMD `Wr_Scratch0/1` 与小数倍频、PF Monitor mV 单位、7 条 x87 f80 曲线、`eff_cal` `CinebenchR11_5` 决胜、`mwindow4..7`/`vclamp` 交互细节、蓝牙报文有符号下溢 UB；修复 `R8I3cMasterController::updateBus`/`getBusChar` 帧载荷布局与 `<<1`/`>>1` 移位、`performBusInit34` Mode 3 vs 9、`updateStatus` `rx[11]` 标志位、24 条 HAL 错误字符串及 Slave `0x26` PID/假冒处理。

## 3. 原版 ELF ↔ 重构 C++ Unicorn 双端锁步证明（Track 3）

新增 4 套可复现的真实 x86_64 ELF（`octool-linux/octool`, `75c193b7`）与重构 C++ 共享核心双端锁步验证工具（均内置 CI 安全 `--selftest`）：

| 锁步套件 | 工具路径 | 实跑向量数 | 比特级精确匹配 | 记录在案的安全加固/策略差异 | 意外差异 |
|---|---|---:|---:|---:|---:|
| 跨 8 族总锁步 | [`analysis/tools/diff-r10-elf-vs-cpp.py`](../analysis/tools/diff-r10-elf-vs-cpp.py) + `r10_cpp_oracle.cpp` | 1,741 | 1,725 | 16 | **0** |
| 主板/VRM/风扇/SIO/时钟 | [`analysis/tools/diff-r10-lockstep-board.py`](../analysis/tools/diff-r10-lockstep-board.py) + `r10_oracle_board.cpp` | 965 | 950 | 15 | **0** |
| AMD/Intel CPU OC & VF | [`analysis/tools/diff-r10-lockstep-cpu.py`](../analysis/tools/diff-r10-lockstep-cpu.py) + `r10_oracle_cpu.cpp` | 1,007 | 932 | 75 | **0** |
| DDR5/数学/色彩/I3C | [`analysis/tools/diff-r10-lockstep-mem-i3c.py`](../analysis/tools/diff-r10-lockstep-mem-i3c.py) + `r10_oracle_mem_i3c.cpp` | 1,051 | 1,005 | 46 | **0** |
| **合计** | **4 套全栈锁步验证** | **4,764** | **4,612** | **152** | **0** |

## 4. 三份原版 `.ko` 内核模块指令级 REA（Track 4）

- 新增 [`analysis/tools/rea-r10-kmod-0.py`](../analysis/tools/rea-r10-kmod-0.py)（`peter_kernel.ko` 6.8）、[`rea-r10-kmod-1.py`](../analysis/tools/rea-r10-kmod-1.py)（`peter_kernel_new.ko` 6.17）与 [`rea-r10-kmod-2.py`](../analysis/tools/rea-r10-kmod-2.py)（`peter_kernel_old.ko` 6.2 + 三模块联合 Unicorn 交叉矩阵）。
- 实证三份原版 `.ko` 均含 26 个 `proc_write` 操作码、0 个 `ioctl`、0 个内核符号导出，并实证原版存在 6.8/6.17 `r32` 竞态、`r64` 拆分、跨页 OOB、EC 无界忙等挂死、`cpuid` ECX 寄存器泄漏及 `read_8x` OOB 缺陷；验证加固版 `port/kmod/octool_hwio.c` + `port/hal/octool_hwio.c`（3A 安全加固 + `port/ci/validate-local.py` SHA-256 锁定）**21/21 加固检查全部通过**，0 阻断性缺口。

## 5. 双固件深度 REA 与云端 8051 Ghidra 流水线（Track 5）

- **X870E Granite Ridge BIOS 2503**：
  - [`analysis/tools/firmware-granite-opaque17.py`](../analysis/tools/firmware-granite-opaque17.py) 进一步解出 17 个不透明无名 PM 字中的 **11** 个（累计 **235/241 = 97.5%** 无名 PM 字、总计 **288/301 = 95.7%**，剩余 6 个 ROM 常量诚实保留为不透明）以及剩余 **2/2** 个不透明 MP5 行（**18/18 逐核 + 12/12 逐目标 = 30/30 100%**）。
  - [`analysis/tools/firmware-granite-unit-chains.py`](../analysis/tools/firmware-granite-unit-chains.py) 完整分类 224 项 SVI3/SMN/DPM/别名生产者链；所有 `same_boot_verified=false` / `mp5_commit_verified=false` / `runtime_write_enabled=false` 诚实边界原封不动保留。
- **WRX90E BIOS 1405（`MBEC-X690-0139` 8051 EC 固件）**：
  - [`analysis/tools/firmware-wrx90-banks456.py`](../analysis/tools/firmware-wrx90-banks456.py) 完整解析 Banks 4/5/6 全部 **103/103（100%）** 跨 Bank 远跳转跳板，并实证 EC RAM Bank 0..4 物理映射（`0xF400..0xF700` + 虚拟 Bank 4 `0xF000..0xF0FF`）。
  - 新增公开固件自动化云端反编译流水线 [`.github/workflows/rea-wrx90-8051-study.yml`](../.github/workflows/rea-wrx90-8051-study.yml)（拉取官方 ASUS BIOS 1405 并按固定 SHA-256 校验后运行云端 Ghidra 12.1.4 MCS-51 分析）。

## 6. 确定性解析器模糊测试、静态分析 CI 与自动化 11 发行版发版流水线（Track 6）

- 新增 [`gui/tests/r10_parser_fuzz_a_test.cpp`](../gui/tests/r10_parser_fuzz_a_test.cpp)（7,744+ 向量）与 [`gui/tests/r10_parser_fuzz_b_test.cpp`](../gui/tests/r10_parser_fuzz_b_test.cpp)（12,646 向量，合计 **20,390+** 确定性模糊测试向量），并注册入 [`gui/core/r9_core_tests.cmake`](../gui/core/r9_core_tests.cmake)，捕获并全部修复 21 项解析器/UBSan 边界问题与 11 项静态分析问题（含浮点转整型 UBSan、SHA-256 空指针、蓝牙有符号下溢、`poll()` 负超时与 FD 泄漏）。
- 新增 [`.github/workflows/r10-static-fuzz.yml`](../.github/workflows/r10-static-fuzz.yml)（`cppcheck` 静态分析 + ASan/UBSan 模糊测试 + 自动发现并执行全部 16 项 `analysis/tools/*.py --selftest`）。
- 新增 [`.github/workflows/release.yml`](../.github/workflows/release.yml)（面向 `v*` 标签的一键 11 发行版构建、产物扁平化去重、`SHA256SUMS.txt` 生成与 5 层私密草稿保护的自动发布流水线）。

## 7. 验证状态与物理硬件边界

- **本地已验证**：静态 Clang 23.1.7（`-static -Wall -Wextra -Werror`）23/23 核心与回归测试（含 `r10_parser_fuzz_{a,b}_test` 与 `r8_registry_integration_core_test`）+ 14/14 R9 CLI 测试、`audit-r10-ghidra-corpus.py` 19/19 `FIXED`（`OPEN=0`）、4/4 Unicorn↔C++ 真实 ELF 锁步套件 **4,764/4,764 向量 0 意外差异**、3/3 原版 `.ko` REA、16/16 `analysis/tools/*.py --selftest`、`port/ci/validate-local.py`、`check-r7-coverage.py --check` 与 `inventory-r8-linux.py --check` 全部通过。
- **云端 CI 验证**：真 Linux Qt 5.12/5.15 `r9-gui-tests.yml`、`r10-static-fuzz.yml`（含 `cppcheck` + ASan/UBSan）、`rea-wrx90-8051-study.yml`、`portable core`、`headless CLI` 与 `portability` 随本次提交在 GitHub Actions 上执行并跟踪至全绿。
- **物理硬件边界**：本轮仍未在真实主板上做物理读写与调参验证；`FlashEC` 实机 SPI 写与 `SlipstreamEC --live` 永久 `-EPERM` 硬拦截、`0xCF9` 双门禁及 X870E Granite Ridge 诚实标志位全部保持不变。

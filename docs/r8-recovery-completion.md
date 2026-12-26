# R8 完整还原交付总览（R8.0–R8.5）

本文档记录 OCTool R8 阶段（R8.0–R8.5）相对于 R7 基线（`578032fc`，`VERSION = 2.0.1`）完成的全部架构、驱动/HAL、核心模块、Qt5 GUI、无头 CLI、打包合规与离线验证交付。R8 以两份旧版固定样本（OCTool 1.5.06 Linux ELF / Windows PE）及新版 Linux 发行包 `octool-linux`（ELF + 3 份 `octool_hwio.ko`：Linux 6.2 / 6.8 / 6.17）为静态只读证据源，绝不修改原始样本，也不加载任何原版闭源 `.ko`。

关联总纲：[R8 还原计划](r8-recovery-plan.md) · [新版 Linux 差异清册](validation/r8-linux-inventory.json) · [逐项缺口清单](validation/r8-linux-gaps.md) · [功能还原状态总表](recovery-status.md)

## 1. 全量范围分母与交付闭环

| 维度 | R8 范围分母 | R8.0–R8.5 交付结果 |
|---|---:|---|
| Qt 元对象清册（新版 Linux ELF） | 722 类（245 应用类 / 477 框架类） | 全部纳入 R8.0 基线清册并归口至 R8.1–R8.4 模块 |
| 原 ELF 未评分应用回调 | 363 个未评分回调（39 类 / 451 目标中） | 全部分解至 R8.4 S01–S10（11 个核心模块 + 独立单测） |
| `MainWindow` 原菜单动作 | 87 个挂载动作（跨版本 92 构造） | 全量纳入 `r7_global_route` 与 R8.1 路由/边界矩阵 |
| 内核模块 `octool_hwio.ko` | 45 个原函数 × 3 份内核（6.2 / 6.8 / 6.17） | `port/kmod/octool_hwio.c`、`port/abi/octool_hwio_abi.h`、`port/hal/octool_hwio.{c,h}` 完整覆盖并锁定安全边界与 SHA-256 |
| R7 遗留缺口项 | 192 项（13 仅缺真机 + 171 有缺口 + 8 未动） | 8 个未动本体全量移植（核心 + Qt5 控件）；171 项软件侧协议/编解码/路由补齐（硬件/固件未知项严格保留边界）；13 项真机验收项保留待实板验证 |
| R8 新增核心实现文件 | 17 个 `gui/core/r8*.cpp` | 全部由 `r8_core_sources.cmake` 与 `gui/r8_gui.pri` 1:1 双向同步注册 |
| R8 面板动作注册表 | 18 个注册入口 / **181** 个 R8 动作 | 统一经 `gui/core/board_panel.cpp::findR8PanelAction()` 分派，与 R7 显式表及硬编码分支 0 冲突 |
| CTest 共享核心回归 | 117 个既有 + 18 个新增 = **135** 个 CTest | 含 17 个切片单测 + 1 个全局注册表集成单测 `r8_registry_integration_core_test` |

## 2. 分阶段交付索引（19/19 全部完成并经独立红队验收）

### R8.1 — 启动路由、Raw VRM 与平台识别
- **主窗口路由与新增平台判定**：[r8-routing-and-actions.md](r8-routing-and-actions.md)
  - 模块：`gui/core/r8_route_actions.{h,cpp}`（4 个动作，`global`）、`gui/core/r7_global_route.{h,cpp}` 扩展。
  - 覆盖 Strix Halo / GPT（`1022:1507`）、GNR-SP（`09a0..09b0`）、NVL `checkvrm`（`0x15/0x16/0x17/0x18`）、fail-closed SMBus `0x20` 探测状态机、只读 Raw VRM 缩放矩阵与 Force Sensor 4/8 区规格分派。

### R8.2 — 内核模块、HAL、总线与 VRM 传输层
- **内核模块 45 函数矩阵与 ABI/HAL 升级**：[r8-kmod-45func-matrix.md](r8-kmod-45func-matrix.md)
  - 实现：[octool_hwio.c](../port/kmod/octool_hwio.c)、[octool_hwio.c (HAL)](../port/hal/octool_hwio.c)、`port/abi/octool_hwio_abi.h`、`port/hal/octool_hwio.h`。
  - 扩展 `Space::Io` / `Space::Ec`、`helper_protocol`、`linux_hwio`、I/O 端口 / EC / SMBus / I2C / PCI 能力边界与拒绝非法访问路径，同步锁定 [validate-local.py](../port/ci/validate-local.py) 的三份权威 LF SHA-256 指纹。
- **总线与 VRM 协议核心**：[r8-bus-vrm-transport.md](r8-bus-vrm-transport.md)
  - 模块：`gui/core/r8_bus_vrm.{h,cpp}`（5 个动作，`global`/`nvl`），覆盖 NVL I2C Master、EC-SMB 邮箱重试/退避及多型号 VRM（含 `vrm3701` 等）读写协议。

### R8.3 — 新板面板、8 大未动功能本体与 6 板遗留缺口
- **三大新增面板（核心 + Qt5 控件）**：[r8-new-panels.md](r8-new-panels.md)
  - 模块：`gui/core/r8_new_panels.{h,cpp}`（8 个动作，`global`/`gpt`/`nvl`）、`gui/r8_new_panels_widget.{h,cpp}`。
  - 完整还原 Strix Halo `gpt_mb`、Nova Lake 双模式 `nvl_mb3`（I2C mode 3 & EC-SMB mode 0，含 `.vro` 读写）及纯 `QPainter` 实现的 `NVLPressureChartWidget`（“Mount Compass” 8 区压力图，零 `QtCharts` 依赖、无关闭泄漏、启动 `autoStart=false`）。
- **8 个 R7 未移植功能本体（核心 + Qt5 控件）**：[r8-unported-panels.md](r8-unported-panels.md)
  - 模块：`gui/core/r8_unported_panels.{h,cpp}`（17 个动作，`global`/`trx50`）、`gui/r8_unported_panels_widget.{h,cpp}`。
  - 涵盖 ARC Monitor（IGCL 后端抽象）、Intel Cryo Cooler（含无符号 CRC 修复）、ENE DRAM RGB（修复槽位前导地址缺陷）、Serial Monitor（含 Record/SVI Decode/Slew Rate）、WHEA Monitor、Force Sensor 4/8 区兼容视图（修复越界缺陷）、TRX50 `am5_tuners` 及 `am5_vrm_module`（VCore0 `@0x84` / VCore1 `@0x90`）。
- **Intel W790 / W890 / Z790 遗留缺口**：[r8-intel-gaps.md](r8-intel-gaps.md)
  - 模块：`gui/core/r8_intel_gaps.{h,cpp}`（7 个动作，`w790`/`w890`/`z790`）。
- **AMD WRX90E / TRX50 / X870E 遗留缺口**：[r8-amd-gaps.md](r8-amd-gaps.md)
  - 模块：`gui/core/r8_amd_gaps.{h,cpp}`（14 个动作，`tr5`/`trx50`/`wrx90e`/`x870e`）。严格保留 X870E 独立捕获 `same_boot_verified=false` / `mp5_commit_verified=false` 及 WRX90E BIOS 1405 外部固件未知项边界。

### R8.4 — 363 个原未评分回调与长尾系统模块（S01–S10）
| 切片 | 模块源码 | 注册动作数 | 适用板型 | 技术文档 |
|---|---|---:|---|---|
| S01 | `gui/core/r84_s01_rw_debug.{h,cpp}` | 8 | `global` | [r84-s01-rw-debug.md](r84-s01-rw-debug.md) |
| S02a | `gui/core/r84_s02a_board_vrm.{h,cpp}` | 23 | `arl, global, nvl, x870e, z790` | [r84-s02a-board-vrm.md](r84-s02a-board-vrm.md) |
| S02b | `gui/core/r84_s02b_board_eng.{h,cpp}` | 20 | `global` | [r84-s02b-board-eng.md](r84-s02b-board-eng.md) |
| S03 | `gui/core/r84_s03_amd_oc.{h,cpp}` | 11 | `global, gpt` | [r84-s03-amd-oc.md](r84-s03-amd-oc.md) |
| S04a | `gui/core/r84_s04a_intel_ctl.{h,cpp}` | 8 | `arl, global, nvl` | [r84-s04a-intel-ctl.md](r84-s04a-intel-ctl.md) |
| S04b | `gui/core/r84_s04b_xoc_pm_tools.{h,cpp}` | 16 | `arl, global, nvl, z790` | [r84-s04b-xoc-pm-tools.md](r84-s04b-xoc-pm-tools.md) |
| S05 | `gui/core/r84_s05_octvb_vf.{h,cpp}` | 11 | `arl, global, nvl, z790` | [r84-s05-octvb-vf.md](r84-s05-octvb-vf.md) |
| S06 | `gui/core/r84_s06_ddr5_mem.{h,cpp}` | 12 | `arl, global, nvl` | [r84-s06-ddr5-mem.md](r84-s06-ddr5-mem.md) |
| S07 | `gui/core/r84_s07_ui_util.{h,cpp}` | 6 | `global` | [r84-s07-ui-util.md](r84-s07-ui-util.md) |
| S08/S09 | `gui/core/r84_s08_s09_db_bt.{h,cpp}` | 7（5+2） | `global` | [r84-s08-s09-db-bt.md](r84-s08-s09-db-bt.md) |
| S10 | `gui/core/r84_s10_i3c.{h,cpp}` | 4 | `global` | [r84-s10-i3c.md](r84-s10-i3c.md) |

### R8.5 — 打包、策略合规与源码归档校验
- **打包、策略与驱动合规门禁**：[r8-packaging-and-policy.md](r8-packaging-and-policy.md)
  - 校验工具：[verify_r85_packaging.py](../analysis/tools/verify_r85_packaging.py) 与 [validate-local.py](../port/ci/validate-local.py)。
  - 确保源码归档不含闭源样本/构建产物/临时目录、`.sh` 权限为 `0755`、不含外部不安全依赖或自动内核模块加载行为。

## 3. 总集成接线（共享核心 / GUI / CLI）

- **共享核心注册中心**：[board_panel_registry.h](../gui/core/board_panel_registry.h) 新增 `RegisteredPanelAction`、`listLegacyPanelActions()` 与 `listR8PanelActions()`；[board_panel.cpp](../gui/core/board_panel.cpp) 汇入全部 18 个 R8 注册入口（共 181 动作），同时完全保留 R7 显式表与既有 `board-panel-decode` 捕获分派。
- **构建系统 1:1 同步**：[r8_core_sources.cmake](../gui/core/r8_core_sources.cmake)、[r8_core_tests.cmake](../gui/core/r8_core_tests.cmake) 与 [r8_gui.pri](../gui/r8_gui.pri) 完整登记全部 17 个核心模块及 18 个新 CTest，保持 CMake 与 qmake 源码清单零漂移。
- **Qt5 GUI 挂载**：[r8_panels_mount.cpp](../gui/r8_panels_mount.cpp) 在既有 0–8 号主标签页之后追加独立 `"R8 Panels"` 标签页，内嵌 `gpt_mb`、`nvl_mb3`（I2C / EC-SMB）、`Mount Compass`（`autoStart=false`）及全部 8 个未动本体控件（共 13 个子页），离线启动无弹窗、无后台轮询线程，不改动既有 0–8 页索引与截图顺序。
- **无头 CLI 扩展**：[r8_commands.cpp](../cli/r8_commands.cpp) 在 `cli/commands.cpp::run()` 中新增只读离线子命令 `r8-actions [--board NAME] [--editable-only|--readonly-only] [--json]`，输出标准 `schema_version=1` JSON 信封（列出全部 181 个 R8 动作及板型筛选），同时不改动 `parse()` 中的 71 条既有命令以保持 [check-r7-coverage.py](../analysis/tools/check-r7-coverage.py) 100% 兼容。

## 4. 验证状态与明确未验边界

### 4.1 已完成的离线全矩阵与静态门禁（2026-12-26 Pass 1+2 全量通过）
- **Windows 宿主机双编译器全量共享核心**：
  - **MSVC 19.44**（`/W4 /WX`）：**135/135** CTest 全量通过（`0` 失败、`0` 跳过、`544.91s`）。
  - **静态链接 Clang 23.1.7**（`-Wall -Wextra -Werror -static`）：**135/135** CTest 全量通过（`544.77s`），PE 导入表审计 **135/135 `bad_dynamic=0`**（零非系统动态运行时依赖），且 `-O0 -std=c++11` 链接审计确认 113/113 核心源文件与 18/18 R8 单测零未定义 `static constexpr` 引用。
- **离线 Ubuntu 24.04.5 LTS QEMU VM 全矩阵**：
  - **GCC 13.3 共享核心**（`-Wall -Wextra -Werror`）：113/113 核心 `.cpp` 零告警，**135/135** CTest 全量通过（`192.94s`）。
  - **GCC 13.3 ASan + UBSan**（`detect_leaks=1 halt_on_error=1`）：**21/21**（18 个 R8 单测 + `r7_global_route_core` + `hardware_core` + `helper_protocol_core`）全量通过，零内存泄漏、零未定义行为。
  - **无头 CLI（`cli/`）**：`octool-cli r8-actions --json` 通过（精确返回 `181` 动作 = `119` 可编辑 + `62` 只读，`legacy_explicit=74`）；`board-panel-decode` 4/4 代表性 R8 捕获通过；5/5 `cli_*_platforms` CTest 通过；单线程 QEMU TCG 模拟下未改动 `cli_test`（98 组）与完整 `test_process.py`（1,780 份 JSON 报告）直接执行全部通过（原生 x86_64 60s CTest 时限交由 CI 实测）。
  - **Qt 5.15.13 集成 GUI 与回归**：5 个 `.pro` 目标零错构建，`offscreen` 与 `Xvfb :99` `xcb` 双后端均通过 `gui-regression` **301/301**、`r8-new-panels-gui-test` **6/6**、`r8-unported-panels-gui-test` **10/10**（双后端合计 634/634），`octool --diagnose` 与 `window-probe` 通过。
  - **离线静态 Qt 5.15.18 EL8 SDK**：`octool`（`-O0` 构建）、`r8-new-panels-gui-test`（6/6）与 `r8-unported-panels-gui-test`（10/10）全部零动态 `libQt5*` 依赖，`offscreen` 与 `Xvfb :99` `xcb` 双后端通过，`--diagnose`、`mountR8Panels` Tab 9（`"R8 Panels"`，13/13 子页）及 `window-probe` 全部通过。
  - **HAL / 内核桩 / 打包策略**：`port/hal` + `port/tests` GCC 严格模式、ASan/UBSan（`detect_leaks=1`）、`test_portability.py`（11/11）、`capture-check`（46 组）、6/6 多内核桩配置（6.2 / 6.8 / 6.17 / 6.17 `CONFIG_ACPI=0` / RHEL 9.4 / RHEL 9.5）及 4/4 负向编译门禁全通过；Linux 真 POSIX 环境下 `verify_r85_packaging.py --check --stage-linux-dir --self-test-mutations`（59/59 原件 SHA-256、50 ELF / 0 RWE、2 条 `libhwloc` 符号链接、`PK-01..PK-08` 8/8、15/15 变异测试、源码包零泄漏）通过。
- **双端台账与本地门禁**：`inventory-r8-linux.py --check`、`check-r7-coverage.py --check`、`verify_r85_packaging.py --check` 与 `port/ci/validate-local.py`（含 3 份 ABI/HAL SHA-256 锁定、全量文档链接校验与确定性源码归档检查）在 Windows 与 Linux 均退出 `0`。
- **变更变异测试与独立红队复核**：R8.1–R8.5 全部 19 个工作包均在合入前完成变异验证及独立只读红队验收。

### 4.2 GitHub Actions 云端 CI 全矩阵验证（`codex/six-platform-panel-recovery`，2026-12-26）

- **Round 1 推送（`459acbaf082343920355144fb2b388af8a2ca352`）**：首轮即通过 11/11 真实内核 Kbuild `.ko` + QEMU 启动与 `insmod`、`baseline_el7`（`301/301`）、8/11 Linux CLI 发行版及 `ubuntu-22.04`/`ubuntu-24.04`/`windows-2022` 共享核心，同时在真实云端新编译器与无 ICU 静态 Qt5 基线上暴露出 3 处跨环境边界并一次性收口于 Round 2 修复提交 `62cf10e836c5c45062d7bb19799703a029537479`：
  1. **GCC 15（`ubuntu26.04`）`-Werror=stringop-overflow=`**：`gui/core/r84_s02b_board_eng.cpp:761` 将 `reply.payload.resize(4u, 0u)` 改为栈缓冲 `std::uint8_t out[4]` + `reply.payload.assign(out, out + 4u)`。
  2. **GCC 14/15（`el10`、`debian13`、`ubuntu26.04`）`-Werror=dangling-reference`**：将 6 个文件（`gui/tests/r7_w890_platform_core_test.cpp`、`gui/tests/intel_uncore_core_test.cpp`、`cli/commands.cpp`、`cli/tests.cpp`、`gui/platformpanels.cpp`、`gui/tests/regression.cpp`）中全部 9 处 `{std::make_pair(...)}` / `{qMakePair(...)}` 花括号范围循环改为具名局部数组。
  3. **静态 Qt 5.15.18 `-no-icu` `QFileDialog` `directoryLoaded` 竞态（Rocky 8 `baseline`）**：`gui/tests/regression.cpp` 为 `openTestFile` 与 `r7OpenFilePair` 提取共享 `selectAndAcceptFileDialog()`（设置目录 + `selectFile` + `fileNameEdit->setText()` + 规范路径核验 + 虚调用 `accept()`），消除 11 项 R6/R7 文件对话框超时。

- **Round 2 验收提交（`62cf10e836c5c45062d7bb19799703a029537479`）— 4 套工作流合计 44/44 任务 100% 通过**：
  - **[`portable core`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51817244824)**（Run `51817244824`）：**4/4 PASS** — `ubuntu-22.04`（`135/135`）、`ubuntu-24.04`（`135/135` + `14/14` ASan/UBSan）、`macos-15`（`135/135`）、`windows-2022`（`135/135`）。
  - **[`headless CLI`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51817244754)**（Run `51817244754`）：**13/13 PASS** — `matrix` + 全部 11/11 Linux 发行版（`el7`/`8`/`9`/`10`、`ubuntu20.04`/`22.04`/`24.04`/`26.04`、`debian11`/`12`/`13`，原生 x86_64 60s CLI CTest 预算全绿）+ `gate`。
  - **[`portability`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51817244784)**（Run `51817244784`）：**26/26 PASS** — `matrix`、`baseline`（Rocky 8 静态 Qt 5.15.18 `301/301`，耗时 `74,048ms`）、`baseline_el7`（Oracle Linux 7 静态 Qt 5.15.18 `301/301`，耗时 `95,896ms`）、**11/11 `kernel`**（真实 `linux-headers` Kbuild `octool_hwio.ko` + QEMU 启动加载 `insmod`）、**11/11 `desktop`**（原生 GUI + `.rpm`/`.deb` 打包 + 干净安装 + 真实 `polkitd`/`pkexec` 授权与 helper 冒烟 + `window-probe` + `check_elf`）及 `gate`（确定性 `dist/octool-2.0.1-src.tar.gz`）。
  - **[`controlled kmod duplicate-load probe`](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/51820593635)**（`kmod-eexist.yml`，Run `51820593635`）：**1/1 PASS** — 实机云端 Runner `Linux 7.0.0-1020-azure` 上真实 Kbuild `octool_hwio.ko` + `insmod` + `-EEXIST` 重复装载防护 + `caps_valid: true` + `rmmod` 全通。

### 4.3 仍需真实物理主板硬件验证的边界（未在实板上验证）
- 以上本地、离线 VM 与云端 44/44 CI 均属于软件/模拟/虚拟内核/容器授权验证。全部六块既有实板（WRX90E、W790、W890、TRX50、Z790、X870E）以及 R8 新增平台与外设（AMD Strix Halo `gpt_mb`、Intel Nova Lake `nvl_mb3` / 8 区 `Mount Compass`、Intel ARC IGCL、Intel Cryo Cooler、ENE DRAM RGB、I3C 硬件总线）的**真实主板 VRM / EC / SMU / PCIe / I3C / SVID / PMIC 事务与物理调参效果均未做实板验收**；实机 SPI EC 刷写路径保持物理拦截与禁用边界。详见 [既有硬件验收清单](hardware-acceptance.md)。
- **强制证据保留声明**：
  - X870E 独立文件对比中 `same_boot_verified=false` 与 `mp5_commit_verified=false` 保持不变，任何离线软件代码不得推定跨文件同次启动或 MP5 实机生效。
  - WRX90E BIOS 1405 的外部硬件引脚、PWM/DAC 物理换算、Timer0 实际晶振频率与分频及固件未解调参源保持未知边界，不得基于标签猜译。

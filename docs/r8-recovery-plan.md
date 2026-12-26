# R8 Linux 完整功能还原计划

基线为 `codex/six-platform-panel-recovery` 的 `578032fc`。路线 B 的交付目标是能从源码构建的主程序和内核后端，沿用原包 `mylib` 与 `com.octool.qt.policy`。本次完成新旧版本比较、入口回放和缺口盘点。尚未实现新增面板，也未加载模块或访问真机。

- [逐项清单](validation/r8-linux-gaps.md)列出 Linux 主窗口的每个动作、旧版与新版槽地址、直接构造线索、192 个未闭环结果和三套模块函数。
- [机器清单](validation/r8-linux-inventory.json)包含全部 Qt 类及方法序号、每个变更符号的地址、调用边、回放、旧证据映射、文件哈希和模块重定位引用。
- [REA 原件对比](validation/r8-rea-comparison.json)保留四组逐文件比对结果与会话能力限制。[生成器](../analysis/tools/inventory-r8-linux.py)可重算其余数据。
- [R7 判定原表](validation/r7-coverage.json)与[原面板记录](original-board-panels.md)保留原来两版的判定范围。本轮“旧”指仓库归档，“新”指本地输入，不推断发布日期或厂商版本号。

## 1. 冻结原件与复用边界

| 对象 | 旧版 | 新版 |
|---|---|---|
| 输入 | `dist/octool-linux.zip` 中的 `octool-linux/octool` | 项目根目录的 `octool-linux/octool` |
| SHA-256 | `44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10` | `75c193b7cff684d8ccfb5550fbfa66acbebccf036fee338dfb1ee3529f34b5d6` |
| 字节数 | 34,184,360 | 34,360,248 |
| ELF 入口 | `0x21cd50` | `0x2202b0` |
| 定义过的函数地址 / 符号名 | 42,122 / 46,112 | 42,338 / 46,347 |
| Qt 类 / 槽 / 信号 / 普通方法 | 720 / 2,201 / 812 / 54 | 722 / 2,214 / 812 / 54 |
| 直接动态依赖 | 45 | 46，新增 `libbluetooth.so.3` |

两包分别有 60 和 59 个文件，其中 56 个逐字节一致，包括 3 个模块、52 个库目录文件和策略。主程序、说明文件内容变化，旧包独有 `aptinstalls.sh` 和 `run_lib.sh`，新包独有 `install_libs.sh`。未运行安装脚本。原包留在本地作输入，不纳入源码提交或分发包。

复用时保留 50 个 ELF 库原字节。两个 44 字节的 `IntxLNK` 记录 `libhwloc.so`、`libhwloc.so.15` 指向 `libhwloc.so.15.6.2`，在 Linux 私有部署目录还原链接并检查解析路径。两版均无 RPATH/RUNPATH。新版有 11 个直接依赖文件名未随库目录提供，详见 `package.libraries.needed_names_absent_from_mylib`。这只是文件名差集。部署验收还要在目标系统逐个核对实际加载路径、符号版本、间接依赖和 Qt 插件。

策略原 action 为 `com.tesbuild9.qt.myaction-name`，绑定 `/usr/bin/octool`。按原文件校验安装位置、启动入口、允许与拒绝分支。开发目录内运行不能据此宣称已获授权。目标是普通用户也能启动离线界面，拒绝授权时不执行设备操作。阶段测试使用模拟授权和设备后端。

## 2. 哪些变化已经定位

REA 的 `compare_artifacts` 判定主程序改变、每个同名模块未变。当前 Windows REA 的 Ghidra 提供方不支持此 ELF 格式，其他提供方未配置或不适用。主程序和一份 ET_REL 模块的 `open_binary` 均返回 `unsupported_provider`。以下函数级证据来自本地 ELF、Qt5 元数据、DWARF、Capstone 及 Unicorn。后续用支持 x86-64 ELF 和 ET_REL 的 REA 提供方逐样本串行复核，记录 SHA、VA 或节内偏移，切换前关闭会话。

### 主窗口

分别回放两版 `Ui_MainWindow::setupUi` 和 `retranslateUi`，模拟 Qt 外部调用。旧结果与 [R7 原菜单](validation/r7-global-init-rea.json) 中 Linux 的动作和菜单完全一致。新版同样创建 87 个动作，82 个挂入 5 个菜单，标题、顺序、归属、动作文字和 UI 成员偏移没有差异。另 5 个动作只创建。该观察止于厂商和板型过滤前，无法确定最后可见性。已挂接的 `actionStress_Mem` 未找到同名自动连接槽，需查显式连接、别名与禁用路径。

87 个动作中找到 83 个同名处理函数。屏蔽相对跳转、调用位移和 RIP 相对位移后有 7 个函数的字节仍不同。再比对直接调用及外跳目标的已定义符号序列，额外发现 Force Sensor。下列优先级按影响面安排，地址为新版 ELF 虚拟地址。

| 动作 | 新地址 | 已见差异与下一项验证 |
|---|---|---|
| Intel Z MB | `0x907070` | 新增 SMBus 探测、VRM 分支及两处 `nvl_mb3` 构造。覆盖 NVL 门控、探测失败、两种模式、旧版回退。 |
| AM5/TR5 MB | `0x90f8a0` | 新增 `gpt_mb`，在常规板名查询前分流。验证识别标志来源及与 WRX90E、TRX50、AM5 路径互斥。 |
| Raw VRM | `0x908bf0` | 函数从 10,563 增到 11,755 字节，出现 `MB_SMB::valid_address`。核对控制器选择、通道、缩放、拒写回读与中断点。 |
| Force Sensor | `0x908150` | 两版处理函数均长 97 字节，构造目标由 `PressureChartWidget` 改为 `NVLPressureChartWidget`。核对线程、单位、超时清空与关闭重开。 |
| Controls | `0x90d450` | 长度不变、屏蔽后仍有差异。另见 `intel_ctl6::npu_clicked` 调用 `disable_enable_device`，再调用 `write_sysfs`。分开验证显示、请求和拒绝后的状态恢复。 |
| OCTVB | `0x90c920` | 650 → 610 字节。对照选择条件、窗口和边界输入。 |
| VF Points | `0x90bb50` | 1,593 → 1,705 字节。核对点表来源、核心类型、缺点及对话框。 |
| V Clamp | `0x90e780` | 854 → 913 字节。核对窗口选择与取消、失败反馈。 |

`board_probes` 已实际回放 **7 组内部路径**，在构造或下一个边界前停止。AMD 三组覆盖非 AMD、普通板名查询、`GLOBAL_IS_STRIX_HALO` 置位后选择 `gpt_mb`。NVL 四组覆盖命中 VZEDC 时先走 `nvl_mb2`、`valid_address(0x20)` 成功时进入 `nvl_mb3(3)`、失败后 `checkvrm()==0x17` 时进入 `nvl_mb3(0)`，以及返回 0x16 时先进入 `nvl_mb`。这里的 0x20 是传入参数。板名匹配、硬件探测结果和全局标志由夹具提供，未执行总线操作。

[当前路由源码](../gui/core/r7_global_route.cpp)中 `amdBoard` 尚无该 Strix Halo 分支，`clientBoard` 的 `nvl_mb3` 只在 Windows 条件下启用。应以原件身份选择新 Linux 行为，保留旧 ELF 与 PE 的既有回放。四个新增 Qt 类的具体清单如下。

- `gpt_mb` 有刷新、按钮 1/2/5、关闭共 5 个槽。
- `nvl_mb3` 有刷新、按钮 1–5、读写字节和关闭共 9 个槽。两种模式需单独核对控件可见性。
- `NVLPressureChartWidget` 有 4 个槽，`pm0_monitor` 从原类的 3 参数变成 2 参数。
- `nvl_pressure_worker` 的 `done` 信号从旧类的 3 参数变成 2 参数，旧 `sel_activated` 槽未在新类表中出现。不能直接按旧接线复用。

### 主窗口以外

718 个共有类的 Qt 字符串及元数据表相同。全程序按定义过的函数名比对，新增 286、旧版独有 51、同名原始字节一致 12,280、不同 33,771、缺少大小 10。一个地址可能对应多个别名，一个名称也可能有多个函数体。地址移动、编译器拆分、框架代码都影响统计。差异数不能换算为新增功能数。

- 追 `VRM_PARENT` 与 `vrm2308/2825/3701`、`startec/stopec`、`NVL_I2C_MASTER`、`InternalI2CBlock/2`、`Rd_EC_I2C_Cmd`。逐一确认构造来源、仲裁、状态复位与失败反馈。保留旧支路的基线。
- `NVL_MEMTWEAKIT_Timings::getval_frommem2` 出现对 `GET_DYNAMIC_FREQ` 的调用。旧 `get_ngu_freq` 与 `AMD_PM_LOG::get_percore_power_offset` 符号缺失，需从读数消费端重追，不能直接认定功能删除。
- 两版 BT Control 都直接构造 `Chat`。新链接依赖和 `linux_bluetooth_client.cpp` 初始化符号仅证明打包发生变化。核对 `ChatClient/ChatServer`、连接生命周期、无适配器与断开重连。单独查 `tree_sit_*` 初始化是否存在用户可达路径。
- 所有 722 类、3,080 个 Qt 方法描述符列在 `qt.new_classes`，包含框架类。优先清点非 Q 前缀的 250 类，再复查其余类及非 Qt 函数。前缀仅用于安排顺序。工作线程、定时器、显式连接、虚调用、隐藏窗口、配置文件和异常分支仍需按可达性追踪。

## 3. 还原缺口与判定口径

[R7 台账](recovery-status.md)中的 521 个去重结果有 329 个具备限定范围的离线对照。下表统计此前已定义的项目，新增 Linux 功能另行登记。不能按 329/521 推算新版整机覆盖率。

| 平台 | 已有离线结果 | 部分 | 本体未还原 | 仅缺真机 | R8 要补的内容 |
|---|---:|---:|---:|---:|---|
| WRX90E | 23 | 9 | 0 | 2 | `tr5_mb2` 两个按钮，EC RAM 偏移、数值及写入反馈，1405 固件槽 5 调用、选择器、引脚与 Timer0 时钟 |
| W790 | 52 | 1 | 0 | 2 | 第一枚 Apply 的 8 路组合顺序、短路中断、编辑残留和独立刷新 |
| W890 | 62 | 11 | 0 | 2 | 5 个直接 EC 编辑写入体、3 个隐藏时钟控件、主次 Apply 和 Dis OCP 作用 |
| TRX50 | 30 | 16 | 2 | 2 | 回退面板 12 字段、Enable、3 个点击路径，`am5_tuners` 与 `am5_vrm_module` 的窗口功能 |
| Z790 | 87 | 105 | 0 | 2 | 78 个 ADL MMIO 位置、14 枚 Intel 按钮、11 个选择项、Windows 发布及数值编辑。另查 41 个保存名至 44 个描述符 |
| X870E | 69 | 31 | 0 | 3 | 19 个公共原量、8 行未标定数组、4 个上游缺口。另有 301 个公共字中的 241 个仍无专用解码 |
| 共享 | 24 | 0 | 6 | 0 | ARC Monitor、Cryo Cooler、DRAM RGB、Force Sensor、Serial Mon、WHEA Monitor |
| **去重** | **329** | **171** | **8** | **13** | WRX90E 和 TRX50 共享 20 项，含两个未闭环点击 |

**192 个结果**在逐项清单中列齐。其中 179 个还有功能、软件或固件工作，不能保证仅凭原件能解决每一个物理量。13 个仅缺对应实板证据，含 6 组 DMI、6 组采集和 1 组同次启动证明。X870E 继续保留 `same_boot_verified=false`、`mp5_commit_verified=false`，不把独立输入当作同机采集。

下列清单存在交集，均不与 192 相加。

| 清单 | 已知范围 | R8 处理 |
|---|---|---|
| `r7.functions` | 144 个逻辑函数中 26 个有局部闭环，110 个部分、8 个未还原 | 15 项同名原始字节一致、109 项不同、2 项旧符号消失、18 项没有旧 ELF 锚点。逐项重放原分支，固件和 PE 单列 |
| `r7.unscored_callbacks` | 451 个已观测分派目标中 88 个进入上表，余下 363 个尚无该表函数体判定 | 按类和方法序号列出旧地址与新候选。优先验证从槽到业务结果，不能仅验证槽被调用 |
| `setup.new.actions` | Linux 已挂接 82 项，按 R7 分类有 55 个待评估、21 个部分或关联、6 个本体未还原 | R7 跨 ELF/PE 挂接并集恰好也是 87，与 Linux 创建的 87 项范围不同。保留 PE 专有项，不强行移植 |
| `legacy_source_bridges` | 12 份旧静态报告中 116 个不同 ELF 入口，已核旧函数哈希并映射同名新符号 | 7 项原始字节相同，109 项不同。对照原有启动、权限、AMD、MSR、MMIO、菜单及 NVL 夹具，不能用旧地址读取新版 |

## 4. 三个模块的还原范围

三个文件在新旧包之间各自相同。三种构建之间存在差异。DWARF 均包含 `peter_kernel.c` 编译单元。先做共用源码与内核适配层，对确有语义差异的构建保留独立测试。

| 原件 | vermagic 内核 | srcversion |
|---|---|---|
| `peter_kernel_old.ko` | 6.2.0-20-generic | `20CB101F4098232D252C707` |
| `peter_kernel.ko` | 6.8.0-94-generic | `598106F2BE0260C240677A8` |
| `peter_kernel_new.ko` | 6.17.0-14-generic | `598106F2BE0260C240677A8` |

排除编译器前缀和模块初始化、退出别名，每份 45 个同名定义函数。清单保存 135 条节内坐标、大小、原始哈希和具名重定位引用。只有 6 个函数的未重定位字节在三份间完全相同。其余 39 个需要区分内核布局、编译和语义变化。重定位引用包含数据引用，不能全部视为调用。

1. **邮箱、入口与生命周期。** 已逐份核对[旧邮箱静态报告](validation/legacy-mailbox-analysis.json)所含的 17 个函数，共 51 条哈希及坐标。接着复核 `open/read/write/mmap/release`、VMA 生命周期、请求解析、MMIO 宽度、完成字、并发关闭及错误状态。GUI 侧 13 个旧入口在新版原始字节均变化，屏蔽相对地址后均一致，仍要比较数据和应答。重点验证 [96 字节请求及错误完成字](legacy-mailbox-contract.md)和[模块加载握手](legacy-module-handoff.md)。
2. **其余 28 个函数。** 分别核对初始化、清理、CPU 枚举与线程、CPUID/TSC/MSR、端口、PCI、EC 忙等待与读写、AMD 特殊地址读取。逐项记录调用方、入参宽度、锁与 CPU 上下文、错误返回、可达性。旧邮箱报告未列入的函数可能已有其他证据，逐个查证后再决定补写范围。
3. **兼容与扩展分层。** [旧 fops 报告](validation/legacy-fops-capabilities.json)的三个模块均无静态 ioctl 回调。现有 [驱动](../port/kmod/octool_hwio.c)和 [HAL](../port/hal/octool_hwio.c)已有实现，[能力查询](module-capabilities.md)属于重构扩展。逐条核对旧 GUI 直接访问与模块路径，保留扩展隔离。加载成功、查询成功、实际读写成功应分别验收。
4. **验收。** 每份构建均需覆盖 45 个函数的适用性结论、原件坐标、测试和对应源码，包含正常、截断、超时、拒绝、未知命令及清理。对原件死等、假成功等行为只做受限回放，产品采用明确失败和超时。按 [legacy_quirk 台账](legacy-quirks.md)区分 `display_only` 和 `write_hazard`，不将危险副作用移植到真机。

## 5. 实施顺序与完成条件

| 阶段 | 工作与主要落点 | 退出条件 |
|---|---|---|
| R8.0 基线，本次 | 固定两份 ELF 和三模块，重算菜单、函数、旧缺口与 7 个入口探针 | 以下重算命令一致。REA 逐文件证据独立保存，未完成的反编译复核单列 |
| R8.1 版本路由 | 先在 [gui/core](../gui/core/) 区分旧 Linux、新 Linux、原 Windows，处理上述 8 个变化入口和 Stress Mem。补回放、[CLI](../cli/commands.cpp)、[GUI](../gui/platformpanels.cpp) 与反向板型用例 | 旧样本保持原行为，7 个内部探针扩为从入口到窗口的产品断言。未知板型和探测错误不得误入写路径 |
| R8.2 模块与传输，可与 R8.1 并行 | 三模块同名函数、HAL、装载、错误契约、EC、SMBus/I²C、VRM。先模拟，后在隔离 Linux 环境验证构建与生命周期 | 三套内核构建及逐函数差异表完成，失败不会伪报成功。单列尚缺的内核环境、签名和实板项 |
| R8.3 新窗口与旧缺口 | 先做 GPT、NVL、压力图与 8 个未还原本体，再清 171 个部分项。按平台共享后端和测试夹具 | 每项有原件、产品入口、成功与错误回放，硬件或固件问题有明确未知量。只展示原量时保留未标定标志 |
| R8.4 全程序查漏 | 按主菜单、隐藏窗、线程、存档、启动与退出逐项追踪 363 个分派和其余 Qt/原生候选，覆盖 DDR5、PMIC、SPD、I3C、风扇、调试、蓝牙等 | 每个可达用户操作绑定原函数、产品代码、用例与状态。框架、重复、不可达项给出排除证据。没有未评估项后再计算整机功能覆盖率 |
| R8.5 安装与验收 | 验证原库私有目录、策略、普通用户、拒绝授权、安装样本、六板交叉边界与清理，独立复核 [实机验收](hardware-acceptance.md) | 重建当前测试列表，执行 MSVC、Clang、GCC、UBSan、全 CLI、所有原件回放、Qt 5.15.13/5.15.18 与 XCB/Xvfb 文件选择。按实跑记录失败和跳过，实板、离线分开签收 |

R5–R7 全量收口报告在此基线未见归档，R8 比对不补签此前回归。实现、验证文档分开提交，原件与本地缓存不入树。未获授权前不推送。

### 本次结果复算

在项目根目录使用带有 pyelftools、pefile、Capstone 5 和 Unicorn 2 的 Python，保留原目录、旧 zip 及报告。脚本只读取原件，指令回放在模拟器中进行。

```sh
python -B analysis/tools/inventory-r8-linux.py --check
```

去掉 `--check` 会重建 JSON 和逐项清单。若需复核所有同名函数，用 `--symbols .tmp-codex/r8-symbols.jsonl` 在已有本地缓存目录导出名称、比较结果和两侧所有地址、大小及哈希。该导出只供本地分析。REA 原始比较记录不由脚本伪造或更新，脚本独立核对文件差异方向。

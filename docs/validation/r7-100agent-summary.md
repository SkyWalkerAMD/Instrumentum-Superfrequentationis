# R7 六平台与共享功能验证

本轮实现提交为 `ae3f0e18e069431663eeaf993e9e42478bb10169`，父提交为 R6 基线 `ef0846966ca380b03d87546c1da618b506dde429`。六块板的 24 条 A–D 路线和 8 项共享原版研究已接到公开的离线入口。已核实的 521 项独立功能中，329 项在指定原版、输入和界面上已还原，13 项仅缺指定真机观测，171 项还有离线缺口，8 项已确认尚未移植功能本体。六块板的实际硬件运行均为 0。[逐项定义及证据](r7-coverage.json) · [可操作的 GUI 和 CLI 样例](../original-board-panels.md#第七轮操作样例)

## 覆盖范围

一个功能项可以是原控件、一行输出、一个选择项、一项操作或一个有明确目标的待测观测。“已还原”要求原件有证据且产品给出可核对的结果。“仅缺真机”要求这个具体问题已经没有其余离线缺口。“部分”包括已找到原函数、但仍缺行为、版本、固件来源或实现的项目。只发现名称且尚未核定功能本体的菜单另记为“仅盘点”。各板合计有 541 个归属，按身份合并 WRX90E 与 TRX50 共享的 20 个 `tr5_mb2` 控件后得到 521 项。[功能清单与归属](r7-coverage.json)

| 板型 | 功能项 | 已还原 | 仅缺真机 | 部分 | 已核实未移植 | 仍影响判断的观测 |
|---|---:|---:|---:|---:|---:|---|
| WRX90E | 34 | 23 | 2 | 9 | 0 | 1405 MBEC 的管脚复用、板上网络、时钟分频和物理传递函数，Windows EC 阅读线程的真实退出时序。[清单](r7-wrx90-inventory.json) |
| W790 | 55 | 52 | 2 | 1 | 0 | 控制器或供电是否实际接受请求，电压和时钟稳定所需时间，特定返回标志的含义。[清单](r7-w790-inventory.json) |
| W890 | 75 | 62 | 2 | 11 | 0 | 控制器实际拓扑和供电对应关系，缺回复时的真机时序，以及只观察到调用边界的其他 EC 功能。[清单](r7-w890-inventory.json) |
| TRX50 | 50 | 30 | 2 | 16 | 2 | 备用窗第一枚 Apply 的 Windows 行为、实板的设备和电源对应，以及随备用窗口打开的调校器本体。[清单](r7-trx50-inventory.json) |
| Z790 | 194 | 87 | 2 | 105 | 0 | Windows ADL 通道逐行格式、数字编辑器、其他选择项和真实设备读回。[清单](r7-z790-inventory.json) |
| X870E | 103 | 69 | 3 | 31 | 0 | 同次启动来源、真实 SMU/MP5 事务及提交、所用 DXE、物理核心与电源对应、计数事件与计时器频率。[清单](r7-x870e-inventory.json) |
| 跨平台 | 30 | 24 | 0 | 0 | 6 | 六项已定位原菜单和构造函数，独立功能本体尚无产品覆盖。其他菜单仍有仅盘点项。[菜单及功能体索引](r7-coverage.json) |
| **独立项** | **521** | **329（63.15%）** | **13（2.50%）** | **171（32.82%）** | **8（1.54%）** | 百分比按各列独立四舍五入。 |

13 项仅缺真机的内容可以逐项核对。每板各需实际 DMI/设备状态与一次该板的只读捕获，共 12 项，X870E 另需证明配对文件来自同次启动。8 项已核实未移植的是 TR5 备用路径的 `am5_tuners`、`am5_vrm_module`，以及共享菜单下的 ARC Monitor、Cryo Cooler、DRAM RGB、Force Sensor、Serial Monitor、WHEA Monitor。工程中的其他原函数仍按现有证据单独评定。[六板、原控件和未移植项目](../recovery-status.md#r7-六个平台与全项目覆盖)

按**原函数**另有 144 个已评估的逻辑入口。26 个已还原限定的完整行为（18.06%），0 个仅缺真机（0%），110 个部分还原（76.39%），8 个功能体未移植（5.56%）。各板的“已还原／部分／未移植”依次为 WRX90E 4／15／0，W790 5／14／0，W890 6／16／0，TRX50 3／12／2，Z790 3／60／0，X870E 2／15／0，共享 4／5／6。各版同一函数和跨板共享函数按身份合并。历史上还验证了 39 类的 451 个原 ELF 方法索引到达回调入口，其中 88 个与这 144 个重合。两份索引的并集是 507 个命名函数，另 363 个只有分派观察、功能体待评估。[逻辑函数表与原分派证据](r7-coverage.json)

原 Qt 元数据在 ELF／PE 分别覆盖 720／358 个类、3,067／1,895 个声明方法、2,201／1,756 个槽，类名并集 835 个，其中两版共有 243 个。ELF 另有 42,122 个去重函数符号地址，PE 有 31,884 个展开表起点，后者可含函数片段。菜单构造 87／91 个动作、实际挂载 82／86 个，构造与挂载的两版并集依次是 92、87。87 个挂载动作中，21 个有功能或相关操作研究，6 个经核实未移植，60 个仅盘点。当前产品可查到 111 组“捕获板名 × 动作”、94 个不同动作名和 71 个一级 CLI 命令。这几种计数对应不同对象。[固定 ELF 与 PE 的 Qt 普查](r7-project-qt-census.json) · [菜单、原生函数和产品入口](r7-coverage.json)

## 六块板的原件、模拟与样本

“原件”列按审计程序的顶层观测口径计数，例如一次窗口操作、一次固件序列或一次原函数独立入口。各行的“模拟”给出该轨一组已执行的 C++ 测量，注明是输入、调用、行还是比对。两种编译器重跑同一套数据只记一份。表中样本可从 **Memory / Motherboard → Original board panel → Open board capture…** 或 `octool-cli board-panel-decode --file 文件` 打开，Intel 内存、AMD PM 和 HOB 的专门入口另标在表内。[分项计数器及命令](../../analysis/tools/check-r7-evidence.py) · [GUI/CLI 完整路径、预期读数和可复制命令](../original-board-panels.md#第七轮操作样例)

### WRX90E

| 轨 | 原版函数、实际行为 | 原件与模拟测量 | 可打开的操作和证据 |
|---|---|---|---|
| A | `tr5_mb2::on_pushButton_clicked` 把编辑值传到槽 5。1405 的 `MBEC-X690-0139` 执行启动寄存器表、Timer0 中断和事件服务。独立回读与活动字可处在不同阶段。 | 3,693 次原件观测，含 893 个固件场景及两版各 1,400 次宿主转换。C++ 核心 3,417 个场景。 | `tmc-slot5-apply-1405`。输入 2400 后读回 `0x0180`，一次服务后的活动字为 `0x0158`。[样本](../../analysis/fixtures/r7-wrx90-a-apply-1405.json) · [原件](r7-wrx90-a-rea.json) · [模拟](r7-wrx90-a-sim.json) |
| B | `rw_ecram::refreshit` 与 Windows 阅读线程分别处理取样与发布。完整页由 256 个单元组成，Linux 短读保留已显示网格与滚动位置。 | 26 次窗口刷新或线程扫描观测。550 次公开解码调用，含 28 次预期拒绝。 | `ecram-bank-view`，GUI 以固定宽度显示完整的 2,873 字节。[样本](../../analysis/fixtures/r7-wrx90-b-linux-full.json) · [原件](r7-wrx90-b-rea.json) · [模拟](r7-wrx90-b-sim.json) |
| C | Windows `tr5_mb2` 构造函数与方法 0 按 13 个编辑框决定哪些读数进入缓存。首次刷新状态在最后的复选框回调返回后才清除。 | 107 次原构造或方法 0 调用。154 次 C++ 公开差分调用，含 125 个不同输入。 | `mb2-named-refresh`。在最后一个编辑框 `lineEdit_13` 填 1，可见 `label_27` 从 4 变 6。[样本](../../analysis/fixtures/r7-wrx90-c-sparse.json) · [原件](r7-wrx90-c-rea.json) · [模拟](r7-wrx90-c-sim.json) |
| D | `MainWindow::on_actionRW_ECRAM_triggered`、`rw_ecram` 构造/关闭/析构和 Qt 定时器处理打开、关闭、再次打开及并存窗口。Windows 阅读线程还有进程共享状态。 | 两版共 6 组原进程序列。223 种不同公开输入，检查定时回调、获准关闭与随后销毁的次序。 | `ecram-viewer-lifecycle`。重叠窗口样本有 2 次定时回调，最后一次在模型的 6750 ms。[样本](../../analysis/fixtures/r7-wrx90-d-windows-overlap.json) · [原件](r7-wrx90-d-rea.json) · [模拟](r7-wrx90-d-sim.json) |

### W790

| 轨 | 原版函数、实际行为 | 原件与模拟测量 | 可打开的操作和证据 |
|---|---|---|---|
| A | `w790_mb::on_pushButton_clicked` 与 `refresh` 中的 FAON/EHV 两行使用各自的输入步进与独立四字节回读。 | 86 次原 Apply 或独立刷新。核心接受 8,932 个场景，另有 27 个预期拒绝。 | `faon-ehv-voltage-apply`。EHV 改为 1810 后请求索引是 132，回读仍显示 1800。[样本](../../analysis/fixtures/r7-w790-a-faon-ehv-apply.json) · [原件](r7-w790-a-rea.json) · [模拟](r7-w790-a-sim.json) |
| B | 同一枚 Apply 中，VCore 和 FIVRA 分别经过 `vrm152c` 的两页，原 `refresh` 在观察到独立回复后才更新标签。 | 124 次原槽调用。核心直接接受 8,743 次、拒绝 32 次。 | `vcore-fivra-voltage-apply`。首路未收到回复时保留 `previous VCore`。[样本](../../analysis/fixtures/r7-w790-b-voltage-missing-reply.json) · [原件](r7-w790-b-rea.json) · [模拟](r7-w790-b-sim.json) |
| C | `w790_vrm_module` 的构造和首次刷新分别从 `vrm152c`、`vrm1528` 读模式及指数，再由各控制器发布所属两页。 | 558 次原函数入口。核心单测接受 524 次、拒绝 104 次，独立的两版对照另核了 46 次解码。 | `vrm-voltage-startup`。保留页样本中 1528 的指数为 −7，FAON 的 VMin 回读为 3906.25。[样本](../../analysis/fixtures/r7-w790-c-vrm-retained-page.json) · [原件](r7-w790-c-rea.json) · [模拟](r7-w790-c-sim.json) |
| D | `w790_mb::on_pushButton_7_clicked` 先分别读取 CLK1、CLK0，再按原顺序产生模拟频率请求。显示值由另行调用的 `refresh` 发布。 | 122 次原 Qt 元调用。核心直接接受 35 次、拒绝 42 次。 | `mb-bclk-apply` 与 `mb-bclk-refresh`。另一通道等待读数时，两框仍可见 100.251 和 99.875。[样本](../../analysis/fixtures/r7-w790-d-bclk-pending.json) · [原件](r7-w790-d-rea.json) · [模拟](r7-w790-d-sim.json) |

两组电压行在原主板窗口属于**同一枚 Apply**。使用合并动作 `mb-voltage-apply` 可以一次编辑四路，依次观察请求、一次提示和随后的独立刷新。四路完整回读显示 1770、1830、970、1800。缺第四个回复时，前三个回复已返回，四个标签一起保留旧值。48 次两版原 Apply、85 次普通或部分公开解码、11 次预期拒绝另有专门记录。[四路样本](../../analysis/fixtures/r7-w790-mb-voltage-apply.json) · [原槽对照及八项公开动作](r7-w790-preintegration.json) · [GUI 实测](r7-gui-integration.json)

### W890

| 轨 | 原版函数、实际行为 | 原件与模拟测量 | 可打开的操作和证据 |
|---|---|---|---|
| A | `w890_mb::refresh` 的 VCore1 分派与 `w890_vrm_module::refresh` 的发布次序分别重放。相同原始回复在各目标上可呈现不同读数。 | 378 次原面板操作。核心 436 个用例。 | `board-vcore1-refresh`、`vrm-rail-refresh`。主板样本的 `label_8` 为 3050、`label_10` 为 1525。[样本](../../analysis/fixtures/r7-w890-a-board-vcore1.json) · [原件](r7-w890-a-rea.json) · [模拟](r7-w890-a-sim.json) |
| B | 两版 `w890_mb::refresh` 经单字节 EC 读函数获取五路电源值，先分阶段保存，后按原 Qt 顺序发布。 | 568 次原刷新。直接核心测试 746 案，包含 30 个预期拒绝。 | `board-ec-rails-refresh`。部分刷新可同时看到 820、1050、1350 和旧行。[样本](../../analysis/fixtures/r7-w890-b-ec-rails-partial.json) · [原件](r7-w890-b-rea.json) · [模拟](r7-w890-b-sim.json) |
| C | `w890_mb` 第二枚 Apply 与独立 `refresh` 分别绑定四个负载线编辑框及四个标签。请求档位与另一组回读共同显示。 | 288 次原面板调用。C++ 默认测试核对 128 个表项写入结果、1,152 个显示阈值。 | `board-loadline-apply`。请求 1、2、3、4，对应独立回读为 4、2、3、5。[样本](../../analysis/fixtures/r7-w890-c-board-loadline-apply.json) · [原件](r7-w890-c-rea.json) · [模拟](r7-w890-c-sim.json) |
| D | `w890_mb` 第一枚 Apply 转换六个电压框，在捕获的父对象请求后显示提示，再按顺序发布六个刷新标签。 | 188 次原槽分派。核心及公开入口完整一轮 382 次调用，包含 29 次预期拒绝。 | `board-voltage-apply`。改第六框时仍可单独读到 MC_VCCD1 的 1093。[样本](../../analysis/fixtures/r7-w890-d-board-voltage-apply.json) · [原件](r7-w890-d-rea.json) · [模拟](r7-w890-d-sim.json) |

### TRX50

| 轨 | 原版函数、实际行为 | 原件与模拟测量 | 可打开的操作和证据 |
|---|---|---|---|
| A | ELF 备用窗 `tr5_mb::refresh` 和第一枚 Apply 分别从命名的控制器读取 VSOC、SoC 偏移、MC、VDDIO 和 Misc 偏移。读取来源随探测结果变化。 | 168 次原窗口观测。核心有 242 个不同测试场景。 | `fallback-rail-refresh`、`fallback-rail-apply`。等待 SoC 偏移的样本保留旧的 `label_42`（−3）。[样本](../../analysis/fixtures/r7-trx50-a-rails-pending.json) · [原件](r7-trx50-a-rea.json) · [模拟](r7-trx50-a-sim.json) |
| B | ELF `tr5_mb::on_pushButton_clicked` 按原顺序处理 12 个编辑框和 Enable，再执行提示与刷新。捕获分别保存编辑、读回及原标签。 | 102 次原件观测。核心接受 52 次、按预期拒绝 21 次。 | `fallback-first-apply`。样本中请求为真、复选框回读为假，`label_49` 为 −15。[样本](../../analysis/fixtures/r7-trx50-b-fallback-first-apply.json) · [原件](r7-trx50-b-rea.json) · [模拟](r7-trx50-b-sim.json) |
| C | 两版 `tr5_mb::on_pushButton_2_clicked` 和 `refresh` 处理八个 LL/OCP 输入，弹窗之后按固定次序发布独立读数。Linux 与 Windows 某些标签接收者和控制器来源不同。 | 1,028 次原按钮或刷新观测。产品覆盖 896 个正常编辑组合、64 个部分接收用例，另测刷新与中途停点。 | `fallback-vrm-feedback`、`fallback-vrm-refresh`。两版可直接对照相同窗口的 `label_32` 等控件。[Linux 样本](../../analysis/fixtures/r7-trx50-c-linux-apply.json) · [Windows 样本](../../analysis/fixtures/r7-trx50-c-windows-apply.json) · [原件](r7-trx50-c-rea.json) · [模拟](r7-trx50-c-sim.json) |
| D | 命名面板 `tr5_mb2::refresh` 在 Windows 的缓存读取之后依次发布 14 个标签，再读 Enable 字节并设置复选框。与 WRX90E 共用同一发布函数。 | 58 次原菜单或刷新观测。公开解码 408 个不同回调快照，其中 384 个在回调前、24 个已完成。 | `mb2-named-publication`。可区分“已读到 Enable”与“复选框 setter 已返回”。[样本](../../analysis/fixtures/r7-trx50-d-checkbox-pending.json) · [原件](r7-trx50-d-rea.json) · [模拟](r7-trx50-d-sim.json) |

原菜单先匹配大小写。`Pro WS TRX50-SAGE WIFI` 和 `Pro WS WRX90E-SAGE SE` 进入 `tr5_mb2`。备用窗样本有意使用不同大小写的 DMI，并提供该版需要的独立探测条件。WRX90E 的 1405 固件捕获只归属于该指定板型。[跨板原菜单、编辑和复选框交叉验证](r7-boundary-wrx90-trx50.json)

### Z790

| 轨 | 原版函数、实际行为 | 原件与模拟测量 | 可打开的操作和证据 |
|---|---|---|---|
| A | ELF `intel_memtime::timings_adl` 发布 26 行自刷新和 ODT 时序。`intel_report::refresh`、`refresh2` 的频率和倍频报告使用独立的逻辑序号、核心类别及读取结果。 | 162 次原件观测。直接测试接受 175 次、拒绝 13 次。 | `intel-memory-decode --file` 可核对 tXSDLL=6808，`core-frequency-report` 的第一个 P 核为 4089。[时序](../../analysis/fixtures/r7-z790-a-self-refresh.json) · [报告](../../analysis/fixtures/r7-z790-a-core-frequency.json) · [原件](r7-z790-a-rea.json) · [模拟](r7-z790-a-sim.json) |
| B | `intel_ctl::on_domain_2_currentIndexChanged` 与 `on_pushButton_4_clicked` 跟踪索引 7–10 的 Ring/Atom 请求，报告从独立 getter 获取上下限与选核状态。 | 168 次原件观测。核心直接接受 144 次、拒绝 27 次。 | `ocmb-ring-atom-apply`、`ocmb-ring-atom-read`。样本的 Min Ring Ratio 回读为 26。[样本](../../analysis/fixtures/r7-z790-b-ring-apply.json) · [原件](r7-z790-b-rea.json) · [模拟](r7-z790-b-sim.json) |
| C | `adl_timings::refresh`、`timings_adl3` 的四张 Linux 只读页有各 44 个标签和值。本轮还核对到 ELF 与 PE 的文本发布调用位置。 | **新增原件执行 0 次**。复核 4 张既有成功页、176 行。产品直接接受 1,160 次、拒绝 209 次，另测公开入口。 | `adl-times-channel-report`。MC0 CH0 的 TCL=20、tPPD=9。仅有 7 行新输入时，离线产品可保留先前完整页。[样本](../../analysis/fixtures/r7-z790-c-adl-times-mc0-ch0.json) · [原件及既有页来源](r7-z790-c-rea.json) · [模拟](r7-z790-c-sim.json) |
| D | `MainWindow::on_actionVF_Points_triggered` 分别探测 Core、Ring。`vfpoints` 和 `vfpoints_ring` 的刷新按钮处理初始列表、逐点枚举、选择与发布。 | 14 次原菜单或刷新入口。公开注册的局部测试直接接受 402 次、拒绝 37 次，另有公开入口接受/拒绝各 4 次。 | `vf-points-list`、`vf-points-refresh`。Linux 样本的第三号 Core 点为 1700 MHz / 0 mV，Ring 点为 1600 MHz / 1 mV。[样本](../../analysis/fixtures/r7-z790-d-vf-points-linux.json) · [原件](r7-z790-d-rea.json) · [模拟](r7-z790-d-sim.json) |

第 23 位代理停在初步定位。协调者复核已有四页、两个版本各一个 setter 指令窗口，完成上述 C 轨的只读部分。Windows 的逐行映射、41 个存储名与 44 个描述符的完整对应，以及私有数字编辑行为仍待恢复。本轮未把该轨计成双版完整原函数。[R6 已归档的原输出](r6-z790-a-rea.json) · [R7 核对程序](../../analysis/tools/replay-r7-z790-c.py)

### X870E

所用参考件是 ASUS ProArt X870E-CREATOR WIFI BIOS 2503、SMU 98.84.0 与该 CAP 内提取的 MP5。应用菜单、SMU 本地内存、MP5 本地内存、PEI 和 DXE 使用各自的地址空间。本轮所有捕获的 `same_boot_verified`、`mp5_commit_verified` 均为 `false`。[固件来源及独立指令复核](r7-firmware-audit.json)

| 轨 | 原版函数、实际行为 | 原件与模拟测量 | 可打开的操作和证据 |
|---|---|---|---|
| A | SMU 的选择器 `0x38148`、调度 `0x37db8` 与回复处理 `0x37ff4` 区分待定状态、返回字、PM 字 294 和本地镜像。MP5 冷启动 `0x26b44` 解包校准记录。 | 86 次原固件指令序列。核心接受 219 个用例。 | `smu-pm-reply`、`mp5-cold-calibration`。就绪样本显示返回值 18.203125、PM 字 294 为 0，等待样本保留 27。[就绪](../../analysis/fixtures/r7-x870e-a-pm-ready.json) · [冷启动](../../analysis/fixtures/r7-x870e-a-cold.json) · [原件](r7-x870e-a-rea.json) · [模拟](r7-x870e-a-sim.json) |
| B | SMU 的取样、累积和公共表发布过程把 15 个原始字解释为直接值、均值或最大值。普通文件可复算软件生产来源及浮点位型。 | 84 次原发布。核心 122 个不同场景，其中 84 个使用原发布观察。 | `amd-pm-decode --file`，二进制另给 `--version 0x620105`。示例中通道电流最大值 34 A、软件请求最大值 1.125 V，其余 13 个新增项保留未知单位。[原始 PM](../../analysis/fixtures/r7-x870e-b-policy-late-rise.bin) · [原件](r7-x870e-b-rea.json) · [模拟](r7-x870e-b-sim.json) |
| C | MP5 的采样、时间门控、保留计数及累积，经独立发布形成每核第 4、12 行和每目标第 6 行。状态可保留前次基线。 | 183 次原件观测。181 次公开导入中，3,077 个 PM 字和相应偏移与预期一致。 | `amd-pm-decode --file`。组合样本可同时比较策略与 17 个计数器结果，物理事件与时间单位仍待测。[组合样本](../../analysis/fixtures/r7-x870e-platform-policy-counter.json) · [原件](r7-x870e-c-rea.json) · [模拟](r7-x870e-c-sim.json) |
| D | IA32 PEI 的核心状态查找与两份 x64 DXE 的 APOB 描述符查找分别选中各自 GUID 的第一个匹配，保留比较顺序、偏移和目标本地状态。 | 87 次原 PEI/DXE 查找。严格 C++ 测试有 29 组投影、2 份实际导入文件。 | `amd-core-status-decode --hob-list` 或 `amd-topology-decode --descriptor-hob`。目标 1 在先时两项偏移为 136、664，记录中的地址只作为值展示。[样本](../../analysis/fixtures/r7-x870e-d-mixed-target1-first.hoblist) · [原件](r7-x870e-d-rea.json) · [模拟](r7-x870e-d-sim.json) |

两份标准 PM 布局含 301 个公共字。基线已有 45 个具备专门软件解释的字，新增 15 个后为 60 个，其余 241 个仍需专门解释。真实供电、采样时刻以及实际已提交设置分别需要相应的独立观测。[公共字逐项索引](r7-coverage.json)

### 共享入口

下列样本均在 **Original board panel** 或 `board-panel-decode --file` 打开。`board=global` 只分派已注册动作。六项主机观测、两项总线读数、两项启动/菜单动作、四项配置/对话框共用这两个入口。[已注册动作和字段](r7-coverage.json)

| 共享功能 | 原件观察 | 模拟及可打开的样本 |
|---|---|---|
| 主机能力、身份与报告 | 原 Linux 模块的首次读与 GUI 获取令牌（21 次），ELF/PE 的 PCI 主桥、ADL 时序和温度目标读数（70 次）。模块版本、应用的 4,096 字节请求及返回的有效字节分别保留。`GET_CAPS_V1` 是移植版的能力查询。 | 核心 381 次调用。`linux-module-version` 显示随附模块版本 1.0.0，`linux-token-first-read` 只解释完整的令牌字节。[模块](../../analysis/fixtures/r7-global-host-module-version.json) · [令牌](../../analysis/fixtures/r7-global-host-token.json) · [模块原件](r7-global-ioctl-rea.json) · [寄存器消费者](r7-global-registers-rea.json) · [模拟](r7-global-host-sim.json) |
| EC 与 SMBus | 两块工作站主板的 EC 面板刷新 90 次，指定的 SMBus 字节、字和块读取有 1,634 次原辅助函数或面板操作。数据返回、Qt 标签发布与下一次采样分别记录。 | 直接核心 1,672 案，另按公开入口比较 1,748 次。`ec-rail-telemetry` 的短字保留旧标签，`smbus-telemetry` 可显示轮询截止后的可见数值。[EC](../../analysis/fixtures/r7-global-bus-ec-w790-short-word.json) · [SMBus](../../analysis/fixtures/r7-global-bus-smbus-word.json) · [EC 原件](r7-global-ec-rea.json) · [SMBus 原件](r7-global-smbus-rea.json) · [模拟](r7-global-bus-sim.json) |
| 启动与菜单 | `MainWindow` 构造、`setupUi` 与条件显隐共 35 次原场景。DMI、主桥和 CPU 系列分别影响菜单分派，观察了 449 次原路由。已查到的窗口、仅到达的分支和未挂载的动作分别记载。 | 591 次归档原件到公开核心的比较。`startup-menu` 在 Linux 构造 87 个动作。Windows `menu-route` 的 W890 样本另打开 `gnr_tuners`。[启动](../../analysis/fixtures/r7-global-route-startup-linux.json) · [分派](../../analysis/fixtures/r7-global-route-w890-windows.json) · [启动原件](r7-global-init-rea.json) · [菜单原件](r7-global-route-rea.json) · [模拟](r7-global-route-sim.json) |
| Profile、文件选择与提示 | `cpufunctions` 第 11/12 槽保存/加载 CCX0…15（44 次原槽操作）。主板提示、Intel 文件选择器及 XOC 子窗口有 48 个原场景。保存保留非空字符串拼写，加载按 Qt 的有符号转换判断是否更新旧框。 | 106 次解码。`ccx-profile-session` 可改最后一框 `cx15` 为 `+0015`，虚拟保存文件第 16 行仍为 `+0015`。`board-apply-notice` 分别显示标题、正文与按钮返回值。[配置](../../analysis/fixtures/r7-global-profiles-roundtrip.json) · [提示](../../analysis/fixtures/r7-global-profiles-notice.json) · [配置原件](r7-global-profiles-rea.json) · [提示原件](r7-global-dialogs-rea.json) · [模拟](r7-global-profiles-sim.json) |

## 原指令与独立产品差分

固件复核固定了八项输入，分别是 OCTool 1.5.06 的 Linux ELF、Windows `Tool.exe`、随附 Qt5Core.dll、WRX90E 1405 CAP 及解出的 MBEC、X870E 2503 CAP 及解出的 SMU 和 MP5。项目总审计还核对 Linux 原包、Qt5Widgets.dll 和三个原始内核模块，共 13 项原件身份。调度、显示和读数通过原指令或固定文件回放，Qt 回调、外部寄存器和设备回复使用各轨注明的有限输入。原应用未在真实驱动上启动。[固件提取位置及长度](r7-firmware-audit.json) · [13 项原件的 SHA-256](r7-evidence-audit.json)

24 份平台原件报告、8 份共享原件报告从固定输入重新生成，与归档报告按 LF 逐字节吻合。24 轨合计 **8,284 次**顶层原件观测，8 项共享研究合计 **2,391 次**。六板盘点也分别重建通过。另有 12 份版本/状态差分报告逐字节一致，共 **830 次**额外原件操作和 **13,079 次**已编译 C++ 产品调用。版本列比较两版原行为或其中已观察的差异，状态列使用固定数据、缺回复、旧值及预期拒绝。[逐字节审计结果](r7-evidence-audit.json) · [可复运行的原件审计](../../analysis/tools/check-r7-evidence.py) · [六份盘点的生成与核实](../../analysis/tools/check-r7-panel-inventories.py)

| 板型 | A／B／C／D 原件观测 | A–D 小计 | 版本差分原件操作 | 版本差分产品调用 | 状态差分产品调用 | 原报告 |
|---|---|---:|---:|---:|---:|---|
| WRX90E | 3693／26／107／6 | 3832 | 90 | 911 | 1947 | [版本](r7-wrx90-edition.json) · [状态](r7-wrx90-state.json) |
| W790 | 86／124／558／122 | 890 | 216 | 234 | 1444 | [版本](r7-w790-edition.json) · [状态](r7-w790-state.json) |
| W890 | 378／568／288／188 | 1422 | 108 | 176 | 1008 | [版本](r7-w890-edition.json) · [状态](r7-w890-state.json) |
| TRX50 | 168／102／1028／58 | 1356 | 166 | 244 | 1371 | [版本](r7-trx50-edition.json) · [状态](r7-trx50-state.json) |
| Z790 | 162／168／0／14 | 344 | 116 | 120 | 1767 | [版本](r7-z790-edition.json) · [状态](r7-z790-state.json) |
| X870E | 86／84／183／87 | 440 | 134 | 442 | 3415 | [版本](r7-x870e-edition.json) · [状态](r7-x870e-state.json) |
| **合计** | | **8284** | **830** | **2127** | **10952** | 六份状态报告新增原件执行为 0。 |

Z790 的 1,767 个状态用例另有 41 个在独立进程中重复运行。用最终 CLI 和批量探针从空目录、增量目录各编译一次，两次生成的状态报告字节相同。固件审计另从原件再生成 5 份已计入上表的报告，复核 201 条原件定位记录、59 个原 ELF/PE 窗口（面板 16／11、菜单路由 16／16）、3 条 UEFI 指令。独立 Ghidra SLEIGH 解码共 56 条，分属 MBEC 银行 1 的 16 条、银行 7 的 4 条、SMU 的 17 条和 MP5 的 19 条。这些数字分别记录重现、静态坐标与指令解码的证据。[Z790 状态复核](r7-z790-state.json) · [面板指令](r7-shared-rea.json) · [路由指令](r7-route-rea.json) · [UEFI](r7-firmware-rea.json) · [固件复核](r7-firmware-audit.json)

## 跨板边界

| 对照 | 新跑原件／公开产品调用 | 原件与产品分别验证到的行为 |
|---|---:|---|
| W790／W890 | 62／223 | 相同四框输入在两板对应不同原对象。W890 另有 MC_VCCD0/1。W790 缺任一回复时四个标签保留旧值，W890 在给定六个回读后可停在指定的逐标签发布位置。24 份分发样本、14 个动作、4,242 项产品断言。[报告](r7-boundary-w790-w890.json) |
| WRX90E／TRX50 | 179／494 | 两个正式板名在两版进入同一命名窗口，复选框由最后一次发布改变。102 组成对样本各比较 19 个字段。备用路径和五个 1405 固件入口另核身份筛选。351 次接受，143 次预期拒绝。[报告](r7-boundary-wrx90-trx50.json) |
| 工作站／客户端 Intel | 486／665 | 工作站菜单按原厂商和 GNR 状态选择。主桥谓词接受的某些设备仍达不到 Z790 核心/时序报告的更窄条件。另复用 9 个归档观察，检查 22 个原字节窗口、10,893 个字段相等或缺席条件。[报告](r7-boundary-intel.json) |
| TR5／ProArt X870E | 207／184 | 按两版原程序将 DMI、主桥厂商、CPU 系列分开改变。相同 ProArt DMI 可随给定系列状态到达不同窗口。仅改变 PM 文件中的一位时，17 项比较中有 1 项变为不一致。两种 HOB 顺序均保留两个未核实标志。[报告](r7-boundary-amd.json) |

四项交叉测试合计 934 次原件观测、9 个复用样本、1,566 次产品调用。合并 24 份平台原件、8 份共享原件、6 份盘点、12 份版本/状态及 4 份跨板报告，**54／54 份、3,598,999 字节**全部复现，差异为 0。28 份实现侧模拟报告另建散列索引。另对两个编译器的公开主板解码入口各输入相同的 206 案（188 份原样文件加 18 个派生输入），覆盖 111／111 组板名与动作。205 案接受，1 案按已知 W890 短块条件返回 `-22`，4,319 个公开字段的规范化结果一致。[逐字节总审计](r7-evidence-audit.json) · [入口检查及覆盖定义](r7-coverage.json)

在源码根目录，可用 `python -B analysis/tools/check-r7-coverage.py --check` 复算功能清单。若要重做二进制审计，先备齐报告列出的固定原件与回放依赖，再按 `reproduce` 节运行原件、盘点、产品、固件及汇总步骤。每次把 `--work` 指向本项目 `.tmp-codex` 下的独立目录。[覆盖复算器](../../analysis/tools/check-r7-coverage.py) · [分阶段命令与依赖](r7-evidence-audit.json)

## 原版怪癖与写入风险

49 项独立行为分成**新增 35 项、复证 14 项**。`display_only` 表示显示、文件状态、读回或固件遥测投影差异。`write_hazard` 要求原软件的设置请求或协议状态存在可证差异。本轮审阅 32 份原件、28 份模拟及 18 份版本/状态/盘点资料。48 种报告标识与 1 种源码注释标识逐一归并，8 项排除或另作处置。每项风险在下表只按一个归属计数，最后一列另示包含共享情况的适用数。[中文行为说明及原行位置](../legacy-quirks.md#r7-原版行为) · [逐项编号、证据及历史关系](r7-legacy-quirks.json)

| 平台 | 新增 display_only | 新增 write_hazard | 复证 display_only | 复证 write_hazard | 单次归属合计 | 含共享项的适用数 |
|---|---:|---:|---:|---:|---:|---:|
| WRX90E | 4 | 0 | 1 | 0 | 5 | 6 |
| W790 | 2 | 3 | 6 | 0 | 11 | 11 |
| W890 | 3 | 2 | 3 | 0 | 8 | 10 |
| TRX50 | 3 | 0 | 1 | 2 | 6 | 8 |
| Z790 | 8 | 1 | 0 | 0 | 9 | 9 |
| X870E | 4 | 0 | 1 | 0 | 5 | 5 |
| 共享入口 | 5 | 0 | 0 | 0 | 5 | 5 |
| **去重合计** | **29** | **6** | **12** | **2** | **49** | 各板适用项有重叠 |

例如，Windows EC 读窗可显示来自两轮采样的同一页，W890 已请求和已发布的数值也可以暂时不同，这两类现象由独立显示/读回证据判定。六项新增写入风险中，五项涉及设置请求的值、顺序或目标，一项涉及协议状态。W790 的四条电压行共享同一个入参限制，归作一项。两项 TR5 旧记录适用于已核实的备用分支。八项写入风险均止于原软件边界，实板效果确认 0 项。[分级、原件证据与排除项](r7-write-hazards.json)

## 投入与收口

四波依次启动 32、28、24、16 位不同子代理，共 **100 位**，协调者另计。实际同时运行的子代理峰值是 **16 位**。容量满时被拒绝的申请和同一代理的后续复核均未重复计数。第 23 位的交接保留“部分”状态，其后由协调者补证的范围见上文 Z790 C。逐位记录含编号、四波归属、交付状态和交接摘要散列。[100 位代理清单](r7-agent-ledger.json)

实现树为 `b28d817de4148e47b729b7d19af1f75c430bd71d`。394 个验证输入路径的联合 SHA-256 为 `436094b6f837b7a8f27121041145e70a37d778e3af9e17b3e3654552c5067b3a`。它覆盖产品源码和 R7 样本，也含验证提交中的一份测试专用对照数据。[MSVC 原生核心回归](r7-msvc-regression.json) · [Clang 原生核心回归](r7-clang-regression.json)

Linux 使用无网、无设备直通的 Ubuntu 24.04.5 TCG 虚拟机。GCC 13.3.0 对全部 104 个链接用产品编译单元执行额外的转换警告检查，诊断数为 0。安装版 ELF 的 SHA-256 为 `bcc04d3057aec45521c010f8ecfd5011ab88a949379fd8fa7386982266d85e78`。110 个对外样本与源码字节一致，含 103 份主板 JSON、3 份 PM JSON、1 份时序 JSON、1 份原始 PM、2 份 HOB 列表。[构建、严格告警及安装清单](r7-cli-regression.json)

CLI 的 366 个实际子进程包括注册的 R7 测试 140 次、相同用例对安装版重跑 140 次、R6 的 42 次和 R5 的 44 次。去掉相同 R7 用例在安装版上的重复运行，共 226 次。335 个子进程返回 0，2 个预期参数拒绝返回 2，29 个预期输入拒绝返回 3。本文操作指南另从冻结的安装版执行全部 11 条命令，逐条核对退出码、离线标志及具体读数。`cli_commands` 的 98 组在确定性 TCG 时钟下按原 60 秒期限通过（51.01 秒）。普通 TCG 使用单独的测试总时限也通过（227.12 秒）。此前普通 TCG 的超时记录保留在报告中。[Linux 进程、时间和退出码](r7-cli-regression.json) · [操作指南](../original-board-panels.md#第七轮操作样例)

Windows 原生核心 CTest 有 117 个不同测试，含 83 个既有测试、24 个 R7 平台轨测试、4 个共享轨测试和 6 个平台整合测试。MSVC 对 96 个产品编译单元及全部 117 份测试启用 `/W4 /WX`，各测试的运行时断言生效。冻结产品的全套 117／117 通过（542.07 秒）。21 份测试源码后来修正有符号转换，MSVC 重编后 21／21 通过（10.94 秒），其余 96 个测试可执行文件、96 个核心对象及静态库与全套验收时逐字节相同。[MSVC 编译选项、对应的二进制及 CTest 记录](r7-msvc-regression.json)

Clang 23.1.7 的额外语法检查曾在 21 份既有测试中发现 38 处有符号转换诊断。修正测试输入的类型后，1,039 条 `assert` 表达式逐字节保持一致。最终以相同的 `-Wall -Wextra -Werror -Wconversion -Wsign-conversion` 编译 96 个产品单元和 117 个测试单元，**213／213 零诊断**，83 份既有测试另经严格语法检查全部通过。最终原生 CTest **117／117 通过**，耗时约 549.3 秒，失败、跳过、禁用、错误均为 0。[Clang 编译单元、选项及逐测试结果](r7-clang-regression.json)

最终 Qt 桌面在隔离的 Ubuntu 上，以 UID 1000、Qt 5.15.13/XCB、Xvfb 和空 XDG 配置运行。R7 的 6 个进程完成 251 项检查、实际接受 33 次文件选择。R6 的 6 个进程完成 164 项检查、6 次选择。合计 **12／12 个场景、415 项检查、39 次文件选择**，全部通过。先前的 395 项检查、35 次选择属于列宽修正前的版本。[最终 GUI 分项、实际点击及二进制指纹](r7-gui-integration.json)

W790 的四路合并数值始终与独立回读一致。早期 Qt Fusion 测试在随后打开文件选择器时出现表头绘制问题。单独的 VCore/FIVRA 明细将 Raw 列自动撑到 2,745 px，视口仅 1,054 px。私有诊断通过限制到 960 px 定位了原因。最终产品在 1,100 × 730 的面板上将该列显示为 351 px，Display 从 x=734 起占 63 px，整列可见。原始 429 个 ASCII 字节在单元格、提示和实际 Ctrl+C 剪贴板中逐字节一致。七次真实文件选择和 59 项断言已包含在最终 R7 数字中。[早期定位与数值对照](r7-w790-preintegration.json) · [最终桌面复验](r7-gui-integration.json)

**本地收口范围。** 本轮结果可用于启动 R5–R7 全量收口。完整 Qt 5.15.13 与 5.15.18 套件，以及历史 CLI 的 1,780 份 JSON 全集，仍留待收口作业。R1–R4 已完成的全量运行有单独的源码和结果。本轮远端推送、GitHub Actions 与真机操作均为 0，当前状态尚不足以推送发布。[R1–R4 历史全量结果和源码版本](r1-r4-closeout.json) · [六板当前状态](../recovery-status.md#r7-六个平台与全项目覆盖)

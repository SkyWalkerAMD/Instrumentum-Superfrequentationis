# 项目调研：Instrumentum Superfrequentationis

日期：2026-10-09（Asia/Tokyo）。源码基线：f1e89d6aa88adb51658106d1268cf24be5f45bca。
本地目录：F:/OpenAI/Codex/project/octool/octool-linux。
本轮审阅生产源码、既有逆向实验、构建和打包流程，复跑可用的本地检查，并通过 GitHub 插件核实远端状态。
这是工程现状调研及证据复核，本轮未新增原二进制算法恢复，也未执行硬件读写。

**项目已形成可构建、可打包、具有跨发行版回归的 Linux 基础工具；
完整 OCTool 超频业务的恢复和实机验收仍未完成。**
后续应优先补齐面板动作到寄存器请求的语义及错误路径。
本轮检查输出、作业状态、日志摘录和 artifact 元数据保存在
[调研证据](validation/project-research-2026-10-09.json)。

## 1. 当前源码与远端位置

| 项目 | 本轮核实结果 |
|---|---|
| 公开仓库 | [SkyWalkerAMD/Instrumentum-Superfrequentationis](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis) |
| GitHub 默认分支 | main，远端提交 f4897d4 |
| 当前工作分支 | research/kmod-eexist-probe，本地与同名远端均为 f1e89d6 |
| 分支差异 | 当前分支比远端 main 多 29 个提交，无落后提交 |
| 本地 main | 0f01f2e，比远端 main 多 3 个提交 |
| 版本 | 2.0.1，README 标注未发布；本轮 GitHub Releases 查询为空 |
| 初始工作区 | 干净；本轮只新增或更新调研文档与证据 |

仅阅读默认分支会遗漏当前研究分支的一批 HAL/模块修正和逆向证据。
本轮未切分支、合并、提交或推送。

## 2. 实际功能与架构

[gui/main.cpp](../gui/main.cpp) 创建五个页签：

| 页签 | 已实现行为 | 边界 |
|---|---|---|
| Information | CPU 型号、在线逻辑 CPU 数、OS、内核、架构和后端信息 | 普通用户可打开；窗口出现不证明硬件访问成功 |
| MSR | 指定逻辑 CPU 的 64 位原始读写 | MSR 编号限定 32 位，CPU 为十进制输入 |
| MMIO | 显式地址和 8/16/32/64 位访问 | 检查宽度、对齐、地址溢出、写值范围 |
| PCI | 原始配置空间读写 | domain 0000、首 256 字节、8/16/32 位 |
| AMD PStates | 配置频率及完整原始值 | 仅 AMD Family 1Ah，并检查 P-state 能力；只读，无电压/电流换算 |

[RegisterPanel](../gui/registerpanel.cpp) 写入前要求确认，不自动回读；
目标变化清空旧结果，失败保留实际错误。
[PStates](../gui/pstates.cpp) 在用户点击后探测 CPU，不对不匹配的 CPU 自动读取 MSR；
显示的是配置频率，不能当作实时频率。
Intel Controls、逐 CCX 调参、VF、内存时序、VRM/SPD/PMIC 等旧面板尚未完整恢复。

~~~mermaid
flowchart TD
    UI["Qt5 GUI：基础信息 / 原始访问 / AMD PStates"] --> A["HardwareAccess：校验与互斥"]
    A --> H["C HAL：能力查询与后端选择"]
    H -->|"能力有效"| D["/dev/mydev：96 字节请求 + mmap 邮箱"]
    D --> K["octool_hwio 内核模块"]
    K --> HW["MSR / MMIO / PCI 核心 / ACPI EC / 端口 / CPU"]
    H -->|"模块不可用且策略允许"| OS["直接 OS 后端：msr / devmem / sysfs PCI 等"]
    F["固定 SHA 的原 ELF 函数样本"] --> E["Capstone / pyelftools / Unicorn"]
    E --> R["行为规格、错误路径和回归证据"]
    R -.-> UI
~~~

| 目录 | 职责及本轮核对重点 |
|---|---|
| [gui/](../gui/octool.pro) | Qt Widgets/Concurrent、C++11；异步请求，HardwareAccess 对共享 HAL 句柄串行化 |
| [port/hal/](../port/hal/octool_hwio.c) | 验证 GET_CAPS_V1 后按功能族选后端；显式旧 MMIO 入口用于对拍 |
| [port/abi/](../port/abi/octool_hwio_abi.h) | 固定 96 字节请求、八个 MMIO 操作码及邮箱布局；能力查询是独立 32 字节 ioctl |
| [port/kmod/](../port/kmod/octool_hwio.c) | 同步分派、每次 open 独立邮箱；默认要求 CAP_SYS_RAWIO 和 CAP_SYS_ADMIN；PCI/EC 使用核心接口 |
| [analysis/](../analysis/docs/linux-porting.md) | 提取和核对原字节，在合成 Qt/OS/硬件边界下执行有界原指令实验 |
| [port/legacy/](../port/legacy/run.sh) | 旧 ELF 私有运行库和诊断实验，与新 GUI 的发行路径分开 |

无模块且不处于 lockdown 时，HAL 可以规划直接后端；实际访问仍可能被系统权限拒绝。
模块某功能族未声明能力时不会自动获得扩展访问资格。新 HAL 能解码 errno 完成字，
旧 GUI 并不使用它，不能继承其错误处理能力。
共享 HAL 句柄仍要求外部串行化，单请求互斥也不证明跨请求硬件事务原子性。
HAL 支持的 IO/EC/CPU 功能族多于 GUI 页签，不能把 API 的存在视为面板已完成。

## 3. Linux 构建与当前提交的 CI

矩阵由 [targets.json](../port/ci/targets.json) 定义，目前限定 x86_64/amd64：
Rocky EL8/9/10、Ubuntu 20.04/22.04/24.04/26.04、Debian 11/12/13，共十个目标。
Rocky 记录不能替代 Alma/RHEL 的独立实测。

发行 GUI 使用 EL8 静态 Qt 5.15.18 基线，并检查 GLIBC/GLIBCXX/CXXABI 与动态库依赖；
每目标另编 native GUI 做回归，安装包仍使用共同的 EL8 基线 GUI。
模块通过 Kbuild 编译探测 API 形状，DKMS 按目标内核重建，产物分为 GUI 和模块 rpm/deb。
正式桌面走 xcb，Wayland 经 Xwayland；EL10、Ubuntu26.04 的 CI 使用 Mutter/Xwayland。
构建入口详见 [多发行版指南](multi-distro.md)。

[portability run 37868105843](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/37868105843)
精确对应 f1e89d6，23/23 作业成功：matrix、baseline、十个 kernel、十个 desktop 和 gate。
本轮读取全部 job 状态，并抽查 matrix、EL8 kernel、EL10 desktop 原始日志：

| 证据 | 本轮观测 |
|---|---|
| Linux 前置 Python 回归 | port 24/24、analysis 54/54，均无跳过 |
| 原指令实验 | 14 组共 4367 项，包括已知忙循环的预期指令预算停止 |
| 采集生命周期 | 46 项：15 项完成、31 项按预期拒绝，无硬件 |
| EL8 kernel | 抽查 24 项 Python 全通过；模块/DKMS 安装、重装、卸载再装作业成功 |
| EL10 desktop | 抽查 QtTest 12 项通过，发行版与 native GUI 两次可见窗口通过 |
| 产物 | 23 份 artifact 元数据；本轮未下载重算安装包哈希 |

4367 是实验场景数，不是已恢复函数数、硬件成功次数或逆向完成比例。
本轮未重新逐文件比较 Linux/Windows 全量模拟 JSON，历史比较仍以原报告为准。

同提交的 [模块探针 run 37868105611](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/37868105611)
成功：runner 内核 6.17.0-1022-azure，能力查询有效，
第二次 init_module 返回 -1/errno 17，设备节点可见且卸载成功。
模块未签名，记录明确 hardware_io_attempted=false。
它不包括四平台寄存器操作、Secure Boot/MOK 或旧 GUI 完整接入。

多数本轮 artifacts 的元数据到期日为 2026-10-16，逆向证据 artifact 为 2026-10-23；
尚无 GitHub Release。安装包应按 run、目标和哈希选择，不能仅凭同为 2.0.1 就混用。
本地已有 dist/packages-3920018/ 等历史交付目录，不代表本次提交的包已下载。

## 4. 最影响后续恢复的既有问题

以下是既有逆向发现的复核，本轮 analysis 回归覆盖了关键负例。
它们属于所研究的旧二进制路径，不是对新 GUI 尚未实现功能的缺陷归因。

| 问题 | 证据与影响 | 后续要求 |
|---|---|---|
| 旧 GUI 完成契约 | 等待完整 64 位 done=1；高位 errno 或无完成会导致等待不结束 | 定义错误出口；可选 guard 目前仅终止进程，不能恢复 GUI 或中断内核内 write 阻塞 |
| 旧 MMIO 地址/宽度 | 部分 Intel 路径读加基址而写传偏移；原内存页请求地址 0；原 64 位 devmem 写丢高 32 位 | 逐调用者恢复平台地址契约和宽度，不按旧缺陷直接重建写入 |
| NVL Profile 导入 | 导出固定 6386 字节，导入只有长度下限；短读仍到第一笔原 MSR 写请求边界 | 完整恢复格式、字段及 Save/Load 对称性，完整校验后再应用 |
| 失败仍显示 Applied | 部分 AMD MP1、Intel MSR/NGU 超时或失败不能阻止后续请求/成功提示 | 区分提交、完成、生效，补足各层错误传播 |
| 业务与实机缺口 | 单位、拓扑、合法范围、固件行为仍有未决项，四平台尚未验收 | 每个动作保留来源、平台限制和验证边界 |

详证：[邮箱契约](legacy-mailbox-contract.md)、[保护层实验](legacy-mailbox-guard.md)、
[Intel NGU](legacy-intel-ngu.md)、[内存页与 64 位路由](legacy-mmio-clients.md)、
[NVL 配置导入](legacy-nvl-profile.md)、[AMD MP1](legacy-amd-mp1.md)、
[逆向覆盖台账](reverse-engineering-status.md)。
原版 ELF 已有 EL 诊断仍停留在 Not supported 对话框，不能用新 GUI 成功窗口代替旧主窗口验收。

## 5. 本轮本地验证

使用现有 Windows Python 3.14.8 和 build/reference-tools，未安装或更改依赖。
WindowsApps 的 Python 别名不可执行，改为直接调用已有解释器；
临时目录放在 build/project-research-20261009/tmp。

| 检查 | 结果 |
|---|---|
| analysis unittest | 54 项：51 通过、3 跳过；跳过项需要 Linux 编译器/ELF fixture |
| port unittest | 24 项：19 通过、4 跳过、1 错误；4 项需要 Linux 编译的 octool_parity |
| validate-local.py | 14 个 Python 文件语法、固定 ABI/HAL 哈希、文档链接、确定性源包及排除规则通过 |
| GUI preflight | 通过，真实工程为 gui/octool.pro |
| 本地 Linux GUI/模块编译、QtTest、实机操作 | 本轮未运行；Linux 结果另引用上述精确提交的远端证据 |

port 错误为 test_regular_snapshot_is_readable：
Python 3.14 的 tarfile.data_filter 在 os.path.realpath(strict=ALLOW_MISSING) 触发
PermissionError [WinError 5]。Windows 权限/路径解析的根因未完全隔离；
未关闭安全过滤，未将其记为通过。
当前 Linux matrix 使用 Python 3.12，同一用例通过，不证明 Windows 3.14 路径已修复。

本地 Capstone 发行元数据为 5.0.9，模块 __version__ 为 5.0.7；
本轮按原样记录，不据此推断已损坏或改换依赖。
完整检查输出与原始日志 SHA 存入调研证据，输出中的环境路径已归一化。

## 6. 接续顺序

1. **完成 NVL Profile 端到端规格。** 当前只到文件门禁和首笔 MSR 请求；
   继续字段布局、保存/加载对称性、应用序列及失败状态。新实现宜先完成纯解析与校验层。
2. **沿四平台入口补全动作。** 优先 Intel Controls、AMD CPU Functions、
   W790/W890/TRX50 的构造、刷新、Qt 连接及后端；
   按“动作 → 原地址 → 来源/单位 → 合法范围 → 错误路径 → 实验”留证。
3. **独立解决旧程序接入与错误恢复。** 保留 96 字节 ABI，明确 guard、阻塞和并发的限制。
4. **正式交付固定版本与证据。** main 和研究分支分离，CI 镜像 tag/软件源仍变化；
   发布需固定提交、目标和包哈希。本轮只记录需求，不合并或发布。
5. **进入实机阶段时执行已有清单。** 当前项目记录为继续离线研究；
   [四平台信息](platform-recovery.md)可复用，未知硬件定义仍需可靠来源。
   [硬件验收](hardware-acceptance.md)覆盖目标内核、签名加载、能力、只读闭环、
   live MMIO 对拍和逐功能验收，容器结果不能代签。

历史文档的计数、哈希和 run 保留当时含义。判断当前状态应优先核对本报告基线、
实际源码和精确提交的 CI；当前不能标记“逆向完成”或“真机全功能通过”。

## 7. 接续修复与研究（2026-10-09）

用户要求继续研究并解决已知issue后，本节记录后续源码改动；上文保留修复前基线。
本地修复未提交或推送，不能继承上文f1e89d6的云端成功状态。

### 已修复：Windows源码快照解包错误

原 `extract_snapshot` 在路径/链接检查后仍调用通用 `tarfile.extractall`。
本机Python 3.14的默认data过滤器调用严格realpath时产生WinError 5，普通README也无法解包。
[Python tarfile文档](https://docs.python.org/3/library/tarfile.html#extraction-filters)说明3.14默认data过滤器；
[realpath文档](https://docs.python.org/3/library/os.path.html#os.path.realpath)说明ALLOW_MISSING仍会传播PermissionError。
本轮修复的是项目对该解包路径的依赖，不声称修复了Windows或Python本身的权限根因。

[run-matrix.py](../port/ci/run-matrix.py)现在先验证整个归档命名空间，再自行复制限定格式的普通文件：
拒绝绝对路径、盘符、反斜杠、穿越、Windows设备名/ADS、大小写别名、重复或父子冲突、链接和特殊文件；
要求单一顶层目录及全新目标目录，以独占创建写入内容，不应用归档所有者/时间/set-id等元数据。
Linux目标先保持0700，全部完成后开放目录遍历并只保留0644/0755的源码执行位。
调用者需将新目标放在受控父目录并在解包期间保持私有；这不是供任意多用户并发修改路径的通用tar工具。

原失败用例现已通过，另加5项归档回归，覆盖非法命名空间、特殊文件、已有目标保护和内容/模式保留。
POSIX模式断言在Windows不执行，后续Linux CI仍需验证这些断言。
静态检查另做实际全源码包的生成→解包→逐文件字节比较，全部一致。

### 已修复：源包收进本地环境文件和密钥容器

`make_source.py`直接遍历文件系统，不会自动执行.gitignore。
用仅含合成标记的临时目录复现：旧实现会打包 `.env`、`.env.local`、`.p12`、`.pfx`。
未读取开发者真实密钥，也没有证据声称历史发布包已经泄露这些数据。

[源包生成器](../port/tools/make_source.py)现排除所有目录层级的 `.env`、`.env.*`，
补充 `.p12`/`.pfx`，并对敏感扩展名作大小写一致的比较；.gitignore同步补上pfx。
[新回归](../port/tests/test_source_archive.py)用合成私有/公开文件验证只保留公开内容，
同时验证确定性及脚本执行位；这组规则不是任意秘密内容扫描器。

### NVL研究推进与尚未修复的旧程序缺陷

新增258字节原函数fixture，完整走过percoreoverride_en及两个固定MSR helper。
59项有界原指令实验和5项回归证明：合成短读0字节也会尝试两笔MSR150请求，随后写1ad、650；
后两者固定数据均为2323232323232323h，尚未读取配置内容。
写失败、短写、seek失败或关闭失败不阻止这段流程；持续busy或部分读取失败则可能卡在无界轮询。
详细原地址、寄存器位型、受控输入及范围见 [NVL研究接续](legacy-nvl-profile.md)。

未改旧ELF、GUI、HAL、内核模块或96字节ABI。旧导入的长度上限、完整读取、字段/平台校验和错误恢复仍未实现；
下一研究入口为0x6187a4之后的逐核数据/索引边界及保存对称性，不把仿真负例通过误称为旧缺陷已修复。

### 修改后验证

| 检查 | 本地结果 |
|---|---|
| port unittest | 30项：26通过、4项因Linux octool_parity未构建而跳过；0失败/错误 |
| analysis unittest | 59项：56通过、3项因Linux编译器/binutils缺失而跳过；0失败/错误 |
| 新NVL前置序列 | 59项符合预期：37到达终点、16预算停止、5原函数返回、1超长读边界停止 |
| validate-local.py | 15个port Python文件兼容3.8语法、ABI/HAL哈希、文档链接、确定性源包及逐文件解包比较通过 |
| GUI preflight | 通过 |
| 本批Linux CI、POSIX权限断言、Qt/native构建与真机 | 未运行；workflow已接入新实验 |

本地环境仍为Windows/Python3.14.8，沿用现有Capstone/Unicorn/pyelftools，未安装新依赖。
结构化计数、源码/fixture哈希及日志见 [接续修复证据](validation/issue-fixes-2026-10-09.json)。

## 8. 深入研究接续：逐核与四组ratio列表

本节更新研究进度，上节验证数字保留为当时结果。逐核阶段新增146项实验，确认VF第16点跨入下一行、
保存/加载往返覆盖、32位乘法溢出、CPU路径和命令核心标识来自不同映射；
证据见[逐核报告](validation/legacy-nvl-cores-windows.json)。

随后240项原指令实验把Load推进到0x618ee6，核对0x1638..0x1677的64字节ratio字段：
四组各两列8项，形成32笔MSR150请求。命令路由还依赖当前NVL_MEM_CFG的三个字段，未恢复这些字段的真实来源。
完整Set/Get helper显示逐项范围检查、低8位截断、Get清空旧列表后分步追加，以及额外read失败沿用轮询数据。
原Save入口先尝试两笔MSR命令，之后才读取64个控件值并截断为字节；已执行字段生成→消费的往返。

新增6633字节fixture、9项回归和CI实验步骤，详细边界见[NVL研究](legacy-nvl-profile.md)，
机器证据见[240项ratio报告](validation/legacy-nvl-ratios-windows.json)及[当前本地验证](validation/legacy-nvl-ratios-local.json)。
这些改动补充了旧程序缺陷证据，没有修改旧ELF或生产硬件实现。该阶段下一入口为时钟、NGU/UFS、其他VF/OCTVB，
下节记录后续结果；当前修改的Linux CI与真机验收仍未执行。

## 9. 深入研究接续：完整存取与外部时钟线程

新增[96项原Save/Load及helper实验](validation/legacy-nvl-apply-windows.json)，推进到两个完整调用者返回。
真实逐核/VF查询、OCTVB构造/查询/析构、UFS、ARL时钟及Wr199均执行原指令，设备回复合成。
确认在2核/查询2点的实例中6386字节导出只有172字节赋值；其余保持受控栈种子。
保存取消前已经发出设备请求，流write/close失败仍显示Saved。原VF查询确能返回16项，完整往返
覆盖下一核首值及OCTVB首字节。OCTVB文件数据复制进临时向量后没有调用setter，随后被析构。

另新增[125项9595时钟实验](validation/legacy-clock-9595-windows.json)，执行14个原函数，包含SMB/EC路由、
数值换算、查询/步进、构造/析构、CPU/PCIe Apply和线程thunk/工作函数。接入完整NVL Load后，
在调用者先行的受控调度中，两个工作线程尚未执行时已生成Applied；后端或sleep错误也不阻止ready置1。
Qt、流、配置、SMB/EC后端及真实调度仍合成，refresh/Qt信号未执行；不把这些行为当成实际硬件设置成功。

19项新回归加入后，本地总计118通过、7项Linux条件跳过、无失败/错误。源码包逐文件往返、确定性、
ABI/HAL哈希、语法、文档链接和GUI preflight通过，详见[完整验证](validation/legacy-nvl-apply-local.json)。
两个新实验已加入CI配置，本批无新云端或真机结果。原ELF、生产GUI/HAL/内核和96字节协议均未改。

完整规格及原地址见[NVL研究后续两节](legacy-nvl-profile.md)。尚需继续配置/拓扑来源、refresh、
Qt间接信号、SMB/EC真实后端及线程生命周期；其他面板的欠缺保持在[覆盖台账](reverse-engineering-status.md)。
以上是研究与反例固化，不能把全项目标记为解析完成。

## 10. 深入研究接续：当前配置的拓扑来源

新增[130项原指令实验](validation/legacy-nvl-topology-windows.json)和8项回归，执行0x2bc5e0..0x2bcbbc构造片段、
MSR54解码和实例标识计算。确认get_cha_mesh_id/get_numccd_iod均为空函数，CHA向量沿用临时栈槽；
UFS索引以0作未设置哨兵，可能用后续同类型CPU覆盖有效索引0；读取后一CPU失败会重复前一CPU标识。
此前仅由合成字段控制的+e18、标志、UFS索引和+dd8来源现已有片段动态证据，并把同一对象接入原ratio/UFS setter。

大构造前半段、后续核心/掩码表、My_Processor_Cores、两个子构造器仍未完整执行；
未把合成MSR位型的碰撞说成真实平台必然发生的冲突。当前全部本地126通过、7项Linux条件跳过、0失败/错误，
源码包及静态检查通过，见[最新验证](validation/legacy-nvl-topology-local.json)。项目整体尚未解析完毕。

## 11. 深入研究接续：完整CPU拓扑及最后的核心表

新增[134项CPU拓扑实验](validation/legacy-cpu-topology-windows.json)，16函数8497字节。
完整执行My_Processor_Cores构造/析构、核心类型/缓存查询、CpuidTx及亲和性包装，
将上一阶段get_instance_id空表重建边界接续到原返回或范围异常。
确认hwloc初始化失败使用传入R12、CPU编号生成依赖排列、亲和性失败继续读取错误CPU、
CPUID计数和映射查询使用不同索引。新增13项回归后，本地139通过/7跳过，见[阶段验证](validation/legacy-cpu-topology-local.json)。

又新增[45项末段核心表实验](validation/legacy-nvl-coremaps-windows.json)，3段1075字节，
9项通过原CPU构造与NVL路由接到末段表生成。确认17个分组写入相邻表，
特定分类还覆盖+ae8/+aec计数；原构造所得33项拓扑也复现邻表写入。
65项边界、排除bit64及calloc失败均有原store记录，新增6项回归。
完整本地145通过、7项Linux条件跳过、0失败/错误，源码包往返、确定性、ABI/HAL哈希、语法、文档链接及GUI预检通过。
证据见[最新验证](validation/legacy-nvl-coremaps-local.json)，规格在[NVL研究末两节](legacy-nvl-profile.md)。

原ELF、生产GUI/HAL/内核和96字节ABI未改，本轮是研究和缺陷反例固化，没有宣称修复原程序。
新CI步骤尚无云端结果；真实OS/CPUID/MSR回复仍合成，未执行异常展开、NVL大构造前段和最终栈收尾。
接续两个子构造器0x2958f0/0x246f60、前置初始化、表消费者和0x5fb110 refresh；项目整体尚未解析完毕。

## 12. 为后续移植准备：子对象与字段契约

新增25函数25511字节，独立执行两个完整NVL子对象构造器、时序析构/描述getter/MSR查询及11个CPU方法。
[639项实验](validation/legacy-nvl-components-windows.json)为623返回、7范围异常边界、9预算停止。
确认构造中的无界查询、101次busy后仍返回数值、标志覆盖、共享MMIO基址临时变更、
降序插值无符号回绕、rails标志追加以及主/辅助时序描述不能直接互换。
同名编译器克隆的提取改为支持校验地址；新fixture与既有Apply fixture均从固定ELF复提取后逐字节一致。

新增[机器可读契约](../analysis/contracts/nvl-components.json)，包含125主描述、44辅助描述、原标签集合、
地址/公式/宽度、源函数哈希以及明确的未决单位/标签绑定。19项回归直接执行原指令，契约可重新生成并逐字节核对。
[平台恢复文档](platform-recovery.md)补充现有HAL复用方式、完整事务锁、显式probe/快照、Qt绑定和五步实现验收顺序。
静态核对0x5fb110 refresh的602个直接CALL位置/27个目标；未将静态依赖当成刷新业务已恢复。

完整本地164通过、7项Linux条件跳过、0失败/错误，详见[本阶段验证](validation/legacy-nvl-components-local.json)。
源码包往返/确定性、ABI/HAL哈希、Python3.8语法、文档链接和GUI preflight通过。新实验/契约比较已加入CI配置，尚无新云端结果。
未改原ELF及生产GUI/HAL/内核/96字节协议；子对象尚未接回完整大构造，时序显示/refresh/Qt、真实设备和其他面板仍待解析。

## 13. 范围更正：Ubuntu22.04向其他系统迁移

作者明确指出“移植”是操作系统/发行版迁移，上一节将其当成功能恢复准备的理解偏离了当前任务。
后续优先运行库/加载器、显示、内核模块、权限和打包安装；既有NVL资料保留，不作为当前主线。

重新核对原ELF，仍要求GLIBC_2.35、GLIBCXX_3.4.29、ICU70/JPEG8，并保留可执行栈属性。
既有十目标绿色是重构基础版；原版历史EL实验仅到Not supported对话框，完整主窗口未通过。
发现原版诊断写死RPM查询和EL10显示判断，不能直接用于Ubuntu/Debian，也缺Ubuntu22.04源系统对照。

现将legacy-runtime扩展到既有targets.json，支持all或子集；增加APT/DNF显示环境准备、发行版/架构校验、
dpkg-query/rpm路由、Ubuntu26/EL10的Xwayland选择。修正对话框停留时间被计入主窗口验证的问题，
补齐诊断工作流的模拟器依赖并新增10项回归。
实现顺序与层级验收见[多发行版移植](multi-distro.md)，本地证据见[本阶段验证](validation/distro-porting-local.json)。
配置准备不代表新目标已运行；本机无Linux Docker/WSL，尚无本批Linux CI或真机结果。原ELF/GUI/HAL/内核/ABI未改。

## 14. 按截图收敛到原发行包组件，并读取Windows参考目录

作者明确需要迁移原包的mylib、octool、三份peter_kernel模块、启动/依赖脚本、polkit和readme。
新增[组件逐项迁移表](multi-distro.md)，把每个原文件对应到现有运行库、DKMS、HAL、打包入口及尚未通过的验收项。
Windows目录用于梳理接口；目标系统优先级尚未进一步指定，当前延续既有Linux矩阵。

直接读取父目录Linux ZIP的60个文件与Windows目录的150个文件，新增
[可重现静态清单工具](../analysis/tools/audit-porting-inputs.py)和[210文件证据](validation/component-porting-inputs-20261009.json)。
Linux ZIP/原程序/三模块哈希延续旧样本；mylib实为52项，含两个IntxLNK普通文件。
45项直接依赖中34项在包内对应ELF，1项对应坏链接文件，10项未附带；这只是文件名覆盖，不是运行闭包通过。
三模块vermagic仍分别为6.8.0-94、6.17.0-14、6.2.0-20，需针对实际目标内核构建候选模块并继续原程序握手/错误应答验收。

Windows两份主EXE哈希与旧参考一致；历史清单较当前多WinRing0x64.sys，未推断缺失原因。
WinRing0/inpout导出可作为MSR、端口、PCI、CPU及物理内存接口参照，不等于已经证明Tool.exe调用路径或接口语义相同。
再次确认当前目录缺少Tool.exe硬导入的opencv_world4140.dll；未检查宿主其他搜索路径或执行参考程序。

旧run_lib.sh有47条系统库unlink；aptinstalls.sh第14行粘连命令并混用包名。
替代方案继续采用应用私有运行库和系统包依赖。当前私有库run.sh拒绝root，原polkit流程与该诊断入口之间
尚需正式启动器设计，不能通过删除限制或修改系统库草率拼接。对应官方加载器、Kbuild、polkit资料已核对并链接。

两次清单生成逐字节一致，210文件SHA再次核对，独立ELF解析器结果一致，三份模块CRC表读取为37/39/36项。
本次没有运行输入程序、加载驱动、部署或新增Linux/真机验证，也未修改生产GUI/HAL/内核及原二进制。

## 15. 最终澄清：先重构，再移植重构产物

作者原文：“我的意思是进行重构，重构完移植到其他系统”。第13/14节将重点放到原二进制跨系统运行，
属于此前的范围理解；其输入事实和实验保留，但不再作为当前交付顺序。
最新主线是从已有功能与协议证据恢复新源码，分开业务、界面、系统后端与驱动，再移植完整重构版本。
README、多发行版文档、功能恢复规格和覆盖台账已统一更正。

开始第一个代码增量：把已有AMD PStates的CPU身份/能力判定、上限采样和频率解码从Qt文件抽到
`gui/core/amd_pstates.*`。核心使用标准C++类型、结构化状态和只读PstateReader，无Qt/OS/HAL依赖；
Qt适配器把它接回HardwareAccess，保持原窗口、错误文字和读取路径。未添加新硬件字段或写操作。
后续其他面板、Linux亲和性/系统信息的分层及多步事务仍待实现。

新增7组独立核心回归场景和自动编译入口；已有Qt回归继续验收实际界面到HAL路径。
本机没有C++/Qt编译环境，新增编译测试明确跳过；port现为41项、36通过、5跳过、0失败/错误。
GUI preflight通过只证明工程输入存在，不是编译成功。详见[本批验证](validation/refactor-core-local.json)。
完整重构与跨系统交付均未完成，不用历史基础版CI或此次源文件拆分代替后续功能与硬件验收。


## 16. 继续重构并使用云端工具链

最新重构提交 `beb10b7` 已把 PStates、寄存器请求/校验/串行服务和 Linux 硬件适配分离。
独立核心四环境通过，Linux 完整矩阵 23/23；EL8 基线与十目标各 13 项 Qt 测试通过，
每目标 26 项 Python 回归无跳过，见[本次源码、测试及产物哈希](validation/refactor-hardware-ci-beb10b7.json)。
当前主线是先完成功能重构，再移植重构版；Windows/macOS 此时只验证核心，尚无硬件后端/完整 GUI。
剩余系统信息、多步事务、其他平台面板和目标真机验收仍待继续。

本次进一步把 Linux HAL 和 CPUID 亲和性迁出 Qt，核心使用标准 C++11 接口；新核心同时拒绝未知地址空间并清空失败输出。
本机的原目录保留其他研究修改，独立云端分支仅提交本轮重构文件。后续工作应沿这些接口继续恢复功能，已有云端工具链可直接复用。

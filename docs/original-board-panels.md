# 原版主板面板的离线回放

R7 可用同一份文件在 GUI 和 CLI 对照原控件的编辑值、提示与独立回读。W790 的四路电压共用一次 Apply，TR5 保留原生复选框，WRX90E 的 EC 窗口可以完整查看 256 格，X870E 可在既有 PM 与 HOB 入口查看新的固件字段。[第七轮操作样例](#第七轮操作样例) · [六平台原函数、覆盖与验证](validation/r7-100agent-summary.md)

R6 可在原面板查看 WRX90E 的两个槽 5 请求源、W790 独立 VRM 与 MC_VCCD、W890 四个电源行与 B0 电压、TRX50 备用窗口的供电和八框 Apply。Z790 新增时序与逐核倍频，X870E 的 PM 快照可呈现两次模型重建和三个公共字。[第六轮双线复验](#第六轮双线复验) · [十二轨原件与验证](validation/r6-platform-summary.md)

R5 的可导入样本覆盖两种原版 TR5 窗口、W790 两台控制器的八框 Apply、W890 双地址写入与刷新、Z790 两套时序入口和 X870E 固件文件比较。[第五轮双线复验](#第五轮双线复验) · [R5 原函数和验证结果](validation/r5-platform-summary.md)

在 **Memory / Motherboard → Original board panel → Open board capture…** 打开 JSON，或给 `octool-cli board-panel-decode --file` 传入同一文件。两个入口调用同一个核心解码器。每行保留原 Qt 控件名、字段名、原始输入、显示文本和原窗口可见性。CLI 的 `data.hardware_accessed` 为 `false`。导入失败会清除上一个文件的字段。

## 第七轮操作样例

下表中的主板和共享 JSON 都可在 **Original board panel** 打开。对可编辑样本，修改表格下方与原控件同名的输入框或 **Enable** 复选框，然后点击 **Simulate Apply**。CLI 可重复使用 `--panel-edit 控件名=值`。每次回放从文件里的原始状态开始。查看请求、模态提示和后续采样时，可分别比较 `data.panel_inputs` 与 `data.fields` 中的 `control`、`raw`、`display` 和 `visible`。[真实 XCB 操作](validation/r7-gui-integration.json) · [CLI 对照及返回值](../cli/test_r7_platforms.py)

| 平台 | 在 GUI 中操作 | 文件中的独立观测 |
|---|---|---|
| WRX90E | 打开 EC RAM 完整样本，横向查看 16 列，再打开短读样本。另开命名刷新样本，改第 16 个输入框 `lineEdit_13` 为 `1` 后 Apply。 | 256 格加表头共 17 行、2,873 个 ASCII 字节。采到第 110 字节时保留旧网格。后一个样本的 `label_27` 从 4 变为 6。槽 5 的另一个样本把 `lineEdit_17` 改为 2400 后，独立回读为 `0x0180`，一次定时服务后的活动字为 `0x0158`。[完整网格](../analysis/fixtures/r7-wrx90-b-linux-full.json) · [短读](../analysis/fixtures/r7-wrx90-b-linux-pending.json) · [第 16 个编辑框](../analysis/fixtures/r7-wrx90-c-sparse.json) · [槽 5](../analysis/fixtures/r7-wrx90-a-apply-1405.json) |
| W790 | 打开四路合并样本，将 VCore 的 `lineEdit` 设为 1790、FAON 的 `lineEdit_3` 设为 995，点击一次 Apply。 | 一次 `Applied!` 之后，VCore、FIVRA、FAON、EHV 四个标签依序显示 1770、1830、970、1800。短读样本只收到前三个回复，四个旧标签仍是 1760、1820、965、1790。[四路合并](../analysis/fixtures/r7-w790-mb-voltage-apply.json) · [缺 EHV 回读](../analysis/fixtures/r7-w790-mb-voltage-pending.json) |
| W890 | 打开主板电压样本，把第三框 `lineEdit_3` 改为 1150，点击 Apply。另开负载线刷新样本。 | 电压页独立回读的 `label_10` 为 1007。负载线页的 `label_24/25/44/45` 依次为 3、8、5、1。电压前缀样本可查看已发布和仍保留旧值的行。[电压 Apply](../analysis/fixtures/r7-w890-d-board-voltage-apply.json) · [负载线](../analysis/fixtures/r7-w890-c-board-loadline-refresh.json) · [部分刷新](../analysis/fixtures/r7-w890-d-board-voltage-partial.json) |
| TRX50 | 打开备用窗口第一枚 Apply 样本，查看 12 个编辑框和 **Enable**。再打开命名主窗口在复选框发布前停住的样本。 | 备用样本的请求复选框为真，独立回读为假，`label_49` 是 −15。命名窗口已读到 Enable 字节、14 个数值标签均已发布，`checkBox` 仍显示假。原版在捕获的下一次 setter 返回后才显示真。[备用窗口](../analysis/fixtures/r7-trx50-b-fallback-first-apply.json) · [命名窗口](../analysis/fixtures/r7-trx50-d-checkbox-pending.json) |
| Z790 | 打开 ADL Times 的 MC0 CH0 样本，再打开保留上一页的样本。在 **Intel Controls → Memory timings → Open snapshot…** 另开 26 行自刷新时序。 | MC0 CH0 的 TCL、tPPD、第一项 rank 数值分别为 20、9、190。只收到 7 行的新请求保留上一页 44 行。自刷新样本可见 tXSDLL=6808、tZQOPER=418、tMOD=109。Windows 四通道逐行显示和 ADL 数字编辑仍待验证。[MC0 CH0](../analysis/fixtures/r7-z790-c-adl-times-mc0-ch0.json) · [旧页](../analysis/fixtures/r7-z790-c-adl-times-retained.json) · [自刷新时序](../analysis/fixtures/r7-z790-a-self-refresh.json) |
| X870E | 在 **AMD tuning → PM telemetry → Open PM snapshot...** 打开策略与计数器组合 JSON。要看二进制 PM，选版本 `0x00620105`，点 **Open raw table...**。在 **AMD tuning → SMU / curves** 选择 **HOB list → Open firmware core status…**，打开混排列表。 | PM 表附加 15 个策略字段。示例软件请求最大值 1.125 V，目标行 6 与捕获值一致。目标 1 在先的 HOB 列表中，核心状态记录位于 136，APOB 描述符位于 664。交换顺序的列表对应 4256 和 136。两项启动与提交标志保持 `false`。[组合 PM](../analysis/fixtures/r7-x870e-platform-policy-counter.json) · [原始 PM](../analysis/fixtures/r7-x870e-b-policy-late-rise.bin) · [目标 1 在先](../analysis/fixtures/r7-x870e-d-mixed-target1-first.hoblist) · [双目标在先](../analysis/fixtures/r7-x870e-d-mixed-dual-first.hoblist) |
| 跨平台 | 打开 CCX Profile 往返样本，在第 16 个框 `cx15` 输入 `+0015` 后 Apply。打开 Windows W890 菜单样本或独立的 EC 短读样本。 | Profile 输出的第 16 行保留加号与前导零，`cx1` 保留空格。Windows 菜单顺序到达 `w890_mb`、`w890_vrm_module`、`gnr_tuners`。W790 的双字节读数只采到 1 字节时，旧标签保持 1180。[配置文件](../analysis/fixtures/r7-global-profiles-roundtrip.json) · [菜单](../analysis/fixtures/r7-global-route-w890-windows.json) · [短读](../analysis/fixtures/r7-global-bus-ec-w790-short-word.json) |

W790 的 VCore/FIVRA 明细样本可用于逐笔看 25 个事件。在 `vcore_fivra_trace` 行单击 **Raw** 单元格，悬停可查看全文，按 **Ctrl+C** 可复制完整的 429 个 ASCII 字节。**Display** 列单独显示事件数 25。[VCore/FIVRA 明细](../analysis/fixtures/r7-w790-b-voltage-apply.json) · [原生 Qt 测试](validation/r7-gui-integration.json)

以下命令使用源码根目录的样本。安装后的默认目录是 `/usr/share/doc/octool-cli/examples/`。

```sh
octool-cli board-panel-decode --file analysis/fixtures/r7-wrx90-c-sparse.json --panel-edit lineEdit_13=1
octool-cli board-panel-decode --file analysis/fixtures/r7-w790-mb-voltage-apply.json --panel-edit lineEdit=1790 --panel-edit lineEdit_3=995
octool-cli board-panel-decode --file analysis/fixtures/r7-w890-d-board-voltage-apply.json --panel-edit lineEdit_3=1150
octool-cli board-panel-decode --file analysis/fixtures/r7-trx50-b-fallback-first-apply.json --panel-edit checkBox=0
octool-cli board-panel-decode --file analysis/fixtures/r7-z790-c-adl-times-mc0-ch0.json
octool-cli intel-memory-decode --file analysis/fixtures/r7-z790-a-self-refresh.json
octool-cli amd-pm-decode --file analysis/fixtures/r7-x870e-b-policy-late-rise.bin --version 0x620105
octool-cli amd-pm-decode --file analysis/fixtures/r7-x870e-platform-policy-counter.json
octool-cli amd-core-status-decode --hob-list analysis/fixtures/r7-x870e-d-mixed-target1-first.hoblist
octool-cli amd-topology-decode --file analysis/fixtures/granite-apob-pair-r4.apob --apob-instance 0x102 --descriptor-hob analysis/fixtures/r7-x870e-d-mixed-dual-first.hoblist
octool-cli board-panel-decode --file analysis/fixtures/r7-global-profiles-roundtrip.json --panel-edit cx15=+0015
```

在 GUI 对照最后一个拓扑命令时，先将 **APOB instance** 设为 `0x102`，点 **Compare APOB descriptor HOB…**，依次选择 HOB 列表和 APOB 容器。软件会选取每种 GUID 的首个匹配，再比较捕获长度。真实 DXE 提供者、描述符地址指向的内存及各文件是否来自同次启动仍待实测。[样例 APOB](../analysis/fixtures/granite-apob-pair-r4.apob) · [固件查找行为](validation/r7-x870e-d-rea.json)

## R1–R4 收口验证

基线 `506235e` 包含 R4 实现 `2294c76` 及其增量证据。收口验证覆盖从 R1 到 R4 变更的全部 52 份样本文件。四份 Qt 压缩捕获展开后均核对原始 SHA-256，MP5 比较另配一份 60 字节模拟接收表。真实 XCB 桌面使用普通用户的 10 套空配置运行。110 次文件选择均核对了完整路径和 Open 按钮。92 次显示匹配，其中 12 次各需两个文件。另有 6 次按预期清空表格并给出拒绝原因，分别对应 W890 短回复、TR5 第一枚 Apply 原指令报告和 WRX90E 原面板指令报告。[XCB 文件选择复验方法](../analysis/tools/qt-board-file-dialog/README.md) · [原版怪癖及真机安全模式建议](legacy-quirks.md)

收口测试源码为 `4c4b6b7`。Ubuntu 的 Qt 5.15.13 和 5.15.18 全量套件各通过 285 项，Linux CLI 通过既有 98 组场景、1,780 份 JSON 与六平台增量断言。X870E 各输入文件之间的同次启动状态仍为 `same_boot_verified=false`。六块主板的真机验收待进行。[完整结果](validation/r1-r4-closeout.json) · [逐项运行日志](validation/r1-r4-closeout-logs.tar.gz)

## 可直接打开的模拟样本

| 板型与动作 | 原版处理函数 | 样本及预期 |
|---|---|---|
| W790 三路电源读数 | `w790_mb::refresh`，ELF VA `0xa2c390` | [三笔 EC 返回](../analysis/fixtures/w790-rails-refresh.json) 依次为 `83 04 80`，PCH_V082、PCH_V105、VNN Main 显示 790、1090、1020。最高位为符号，低七位是幅值。 |
| W890 VRM 与主板刷新 | `w890_vrm_module::refresh`，`0xa479d0`；`vrm192c::return_gamer_values`，`0x3d1a10`；`w890_mb::refresh`，`0xa3e080` | [VCore_1.8V_In](../analysis/fixtures/board-w890-vrm-refresh.json) 展开七个控件。也可从[完整的 12 笔模拟 EC 事务](../analysis/fixtures/board-w890-vrm-ec-refresh.json) 开始。Temp Scale 索引越过下拉项时显示为空，同一返回值的两个半字节仍分别选择 DVID Slew Up/Down。[五路 EC](../analysis/fixtures/board-w890-rails-refresh.json) 使用 W890 的独立地址和顺序。 |
| WRX90E 双时钟与 Vcore0 | `tr5_mb2::refresh`，`0x9cd670`，调用 `rd_cg_bclk_fd1/fd0` | [双时钟](../analysis/fixtures/board-wrx90e-clocks-refresh.json) 显示 CLK1=100、CLK0=200。D2 探测失败时，原窗口隐藏 CLK0，刷新仍读取它。[EC 选择器 0](../analysis/fixtures/board-wrx90e-vcore0-refresh.json) 显示 Vcore0=1535、Core0 Offset=35。 |
| TRX50 两路负载线与 Enable | `tr5_mb2::on_pushButton_2_clicked`，`0x9cf6d0`，`wr_ll_tr5` / `rd_ll_tr5`，`0x3ad6f0` / `0x3ad020` | [一接收、一拒绝](../analysis/fixtures/board-trx50-loadline-apply.json) 请求档位 2 和 7，原信息窗显示 Applied!，两路模拟设备实际回读 2 和 6。[Enable](../analysis/fixtures/board-trx50-enable-refresh.json) 来自 EC bank 2、寄存器 `0x5d` 的 bit 3。 |

源码中的这些样本位于 `analysis/fixtures/`，CLI 安装包中的目录为 `/usr/share/doc/octool-cli/examples/`。例如在源码目录运行

```sh
octool-cli board-panel-decode --file analysis/fixtures/board-trx50-loadline-apply.json
octool-cli board-panel-decode --file analysis/fixtures/board-trx50-loadline-apply.json --vcore0 4 --vcore1 1
octool-cli intel-memory-decode --file analysis/fixtures/z790-adl-timings-simulated.json
```

### 板型与捕获格式

顶层必填 `schema`（数字 1）、`board`、`pci_vendor`（数字）、`action` 和 `inputs`。文件上限 64 KiB。W790/W890 的原菜单使用 PCI 厂商谓词和缓存布尔值 `gnr_sp`。在非 AMD 分支上，false 进入 W790，true 进入 W890。WRX90E/TRX50 要求 AMD 厂商值 `0x1022` 或 `0x1002`，以及 `dmi_product` 中区分大小写的子串；原菜单先找 `WRX90E`，再找 `TRX50`。核心核对显式板名与这些条件。它们描述捕获中的分派条件，实际上电的板型身份仍需另行验收。[原菜单与谓词](legacy-menu-routing.md)

W790 与 W890 共用 EC 符号幅度换算。两板按各自原指令验证设备地址、命令和顺序。W790 与两块 TR5 板共用时钟算式，W790 的两个字段始终可见。两块 TR5 板共用 `clocks-refresh`、`vcore0-refresh`、`enable-refresh`、`loadline-refresh` 和 `loadline-apply`。在负载线模拟中，两路设备分别提供初始寄存器字、写入接收状态和读取结果。空编辑框跳过写入；缺少读数时，界面标出不可用。原菜单中的 VCore0/VCore1 标签保留原文。字段的物理核心、工程单位和电气效果均待实测。

导入负载线样本后，GUI 可修改 VCore0/VCore1 编辑框并点击 **Simulate Apply**。CLI 可用 `--vcore0` 和 `--vcore1` 设置相同输入。每次都从文件中的两路设备初值开始，留空的一路跳过写入。在上面的 4/1 样例中，第一路接受 `0xc88c`，第二路拒绝 `0xc8e1`，读回的档位为 4/6。

## Z790 与 X870E

Z790 使用 **Intel Controls → Memory timings → Open snapshot…** 和 `intel-memory-decode`。样本模拟 06_B7、8086:A700，稀疏通道的第一条有效项目选择原目标 3，CMD Rate 显示 3，tRPab_ext 显示 18。两项分别取原 MSR 邮箱索引 `0x17` 的位 4:3 加一和索引 `0x06` 的位 12:8。原 `adl_timings::refresh`（`0x6a7ce0`）调用 `timings_adl3`（`0x3043b0`）。最后一次带载荷的回复即使仍忙，原格式器也可以生成文本。捕获同时保留其确认状态。[样本](../analysis/fixtures/z790-adl-timings-simulated.json) · [字段和失败条件](intel-memory.md)

X870E 使用 **AMD tuning → SMU / curves → Open Shaper file…** 和 `amd-curve-shaper-preview --save-area FILE`。在 **ASUS ProArt X870E-CREATOR WIFI BIOS 2503 / SMU 98.84.0** 上，两份 DXE 模板提供 15 个零初值。上传将配置 `+0x4c0` 原位映射到 SMU 本地 `0x13984`。命名 PCD `0x520` 的 15 字节写入相邻的已保存偏移 `+0x4cf`。预览始终采用文件内的数值。完整、独立的槽 2 给出已保存的 64 位特性掩码及 bit 8。只有槽 5 时仍显示 15 个点，掩码保持未知。实际开机的配置和回调执行状态仍需独立采集。[固件与槽位证据](validation/six-x870e.json) · [DXE 到 SMU 的传输](validation/six-x870e-upload.json)

随附的 `granite-shaper-feature-mask-fresh.qz` 和 `granite-shaper-feature-mask-reversed.qz` 是原指令在模拟内存生成的两种槽位布局。以下命令在项目内解出第一份并导入。两份均显示掩码 `0x8000000100000100`。

```sh
python3 -c "from pathlib import Path; import zlib; p=Path('.tmp-codex/tmp'); p.mkdir(parents=True, exist_ok=True); b=Path('analysis/fixtures/granite-shaper-feature-mask-fresh.qz').read_bytes(); (p/'shaper-save.bin').write_bytes(zlib.decompress(b[4:]))"
octool-cli amd-curve-shaper-preview --save-area .tmp-codex/tmp/shaper-save.bin
```

## 复验

原版 Linux x86-64 ELF 的 SHA-256 为 `44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10`。脚本静态读取原字节，在 Unicorn 中执行处理函数，EC、MSR、PCI、Qt 和固件交互按各报告列出的边界模拟。每份报告记录对应模块、地址、范围和反例。常用环境为 Python 3.10 以上、Unicorn 2.1.4 与 Capstone 5.0.7。

```sh
python3 analysis/tools/replay-board-w790.py --elf "$ORIGINAL_ELF"
python3 analysis/tools/replay-board-w890.py "$ORIGINAL_ELF" --check docs/validation/six-w890.json
python3 analysis/tools/replay-board-wrx90e.py --elf "$ORIGINAL_ELF"
python3 analysis/tools/replay-board-trx50.py "$ORIGINAL_ELF"
python3 analysis/tools/replay-board-z790.py "$ORIGINAL_ELF"
python3 analysis/tools/replay-board-boundaries.py --binary "$ORIGINAL_ELF"
```

六组报告分别为 [W790](validation/six-w790.json)、[W890](validation/six-w890.json)、[WRX90E](validation/six-wrx90e.json)、[TRX50](validation/six-trx50.json)、[Z790](validation/six-z790.json) 和 [X870E](validation/six-x870e.json)。[跨板对照](validation/six-board-boundaries.json) 检查共用控件、厂商及 DMI 分派、错误寄存器地址和错投板型。

Windows Release 核心通过 47 个测试，最后修改涉及的六个目标均已重建复验。在无网 Ubuntu 客体内，Qt 5.15.13 和 5.15.18 各自通过全部 276 个 GUI 测试。交付的桌面程序使用 xcb，在两套独立用户配置中各打开六板样本并核对显示，12 次均通过。Linux CLI 通过六平台的 36 次进程调用与既有 1,780 份 JSON 回归，另外逐项匹配了 Z790 原指令的 10 份邮箱显示。[本机原指令与共享核心](validation/six-platforms-local.json) · [Linux 集成回归](validation/six-platforms-integration.json) · [桌面文件选择复验方法](../analysis/tools/qt-board-file-dialog/README.md)

## 第二轮逐项复验

| 平台 | 可导入的输入 | 原版回放与显示 |
|---|---|---|
| W790 | [两次读取 0x28](../analysis/fixtures/board-w790-loadline-refresh.json) | 两次各自停 EC、选设备 `0xbe` 页 0、读命令 `0x28` 并恢复 EC。`vrm152c::rd_ll` 与 `rd_ll2` 使用不同阈值。同一 `0xc880` 的 VCore LL 显示 2，FIVRA LL 显示 1。全部 16 位回字都对应一个档位。[原指令与 Windows/ELF 对照](validation/w790-vrm152c-loadline.json) |
| W890 | [双行值](../analysis/fixtures/board-w890-vrm-dual-refresh.json) 或 [24 笔 EC 事务](../analysis/fixtures/board-w890-vrm-dual-ec-refresh.json) | `0x78d` 选择 `vrm1929`，地址 `0xa4`。行 0 绑定 FAON_1.0v_In，行 1 绑定 FIVRA_1.8V_In。两行 DVID 分别来自元素 4 和 5。原刷新先检查两行长度，再写入本组 14 个控件。[控件绑定](validation/w890-dual-refresh.json) · [EC 顺序](validation/w890-dual-ec.json) |
| WRX90E | [第一枚 Apply 的 12 个编辑框](../analysis/fixtures/board-wrx90e-first-apply-all.json) | `tr5_mb2::on_pushButton_clicked`（`0x9ce3e0`）区分空框和转换为零的非空字符串。原 Vcore0 抑制同次 Core0 Offset，VSOC 抑制另三个偏移框。单独输入 Core0 Offset 为 −35 可写入 `0xfff9`，原刷新以无符号读数显示 327645。TMC 的刷新标签固定显示 2400。[52 组按钮与刷新回放](validation/tr5-first-apply-fields.json) |
| TRX50 | [勾选 Enable](../analysis/fixtures/board-trx50-first-apply.json) 或 [取消时拒写](../analysis/fixtures/board-trx50-first-apply-rejected.json) | 同一原槽先读 bank 2 的 `5c/58/5d/59`。勾选写 `58/5c/59/5d`，取消写 `59/5d`。原窗口先提示 `Write / Applied!`，随后按实际回读的 `5d.bit3` 更新复选框。[原事务与失败用例](validation/tr5-first-enable.json) |
| Z790 | [两个窗口的 tPPD](../analysis/fixtures/z790-tppd-sources-simulated.json) | ADL Times 随选行再次取邮箱索引 6。Intel Mem Timings 根据 MC0 的 16 个 RTL 字节读 `E000` 或 `1E000`。两者均用位 23:20，样本显示 7 和 11。原字、读数状态与来源分别保留。[双窗口证据](validation/six-z790-tppd.json) · [快照格式](intel-memory.md) |
| X870E | [主机配置](../analysis/fixtures/granite-shaper-upload-host.qz) 和 [SMU 本地镜像](../analysis/fixtures/granite-shaper-upload-local.qz) | 在 ProArt 2503 / SMU 98.84.0 模拟运行中，主机 `+0x4c0/+0x4cf` 两段各 15 字节，对应 SMU `0x13984/0x13993`。不同运行可给出完全相同的内容，同一运行随后写入可令三个保存值改变。本阶段提供的原版 Linux 安装归档没有成对采集记录。[样本审计](validation/x870e-same-boot-audit.json) · [跨平台对照](validation/r2-boundary-crosscheck.json) |

在主板面板打开 TR5 的 `first-apply` 样本后，可修改具备模拟设备初值的编辑框和 Enable，再点击 **Simulate first Apply**。每次从文件中记录的设备初始状态回放。CLI 的 `--vcore0-value`、`--core0-offset` 和 `--enable on|off` 对应这枚按钮。其余原编辑框可用可重复的 `--field 控件名=文本`。未覆盖的控件沿用样本输入，显式空字符串会清空对应框。

`inputs.enable_readback` 可以单独提供最终回读的 `5d` 字节。CLI 分别返回 `requested_enable` 和 `enable_readback`，GUI 执行后按已完成的回读更新复选框。用 `"enable_wait":{"phase":"apply","reg":88}` 模拟预读寄存器 `58` 一直未就绪时，结果停在提示之前。改为 `{"phase":"refresh","reg":93}` 时，结果包含提示，回读仍为未知。离线回放保留已完成的事务并立即返回。

```sh
octool-cli board-panel-decode --file analysis/fixtures/board-w790-loadline-refresh.json
octool-cli board-panel-decode --file analysis/fixtures/board-w890-vrm-dual-ec-refresh.json
octool-cli board-panel-decode --file analysis/fixtures/board-wrx90e-first-apply-all.json --vcore0-value "" --core0-offset -35
octool-cli board-panel-decode --file analysis/fixtures/board-trx50-first-apply-rejected.json --enable off
octool-cli intel-memory-decode --file analysis/fixtures/z790-tppd-sources-simulated.json
```

X870E 在 **AMD tuning → SMU / curves** 选择 **SMU local memory (base 0) → Compare with host configuration…**，依次选择 SMU 镜像与主机文件。源码中的两个 `.qz` 输入使用 Qt qCompress。下面的命令将其解到项目内，并调用同一比较器。

```sh
python3 - <<'PY'
from pathlib import Path
import zlib

destination = Path('.tmp-codex/tmp')
destination.mkdir(parents=True, exist_ok=True)
for name in ('host', 'local'):
    packed = Path(f'analysis/fixtures/granite-shaper-upload-{name}.qz').read_bytes()
    data = zlib.decompress(packed[4:])
    assert len(data) == int.from_bytes(packed[:4], 'big')
    (destination / f'{name}.bin').write_bytes(data)
PY
octool-cli amd-curve-shaper-preview --smu-local .tmp-codex/tmp/local.bin --host-config .tmp-codex/tmp/host.bin
```

主机输入可为上传的 `0x594` 字节，或本固件两种完整 DXE 分配 `0x598/0x59c`。界面同时列出两份输入的 15 个基线、15 个保存偏移，以及整个上传前缀是否相同。真实同次启动及回调执行仍需采集时序和来源记录。

### 用原文件复验第二轮结果

以下命令在源码根目录运行。`ORIGINAL_ELF` 指向原包的 `octool-linux/octool`，`ORIGINAL_WINDOWS_PE` 指向对应 Windows 程序，`OCTOOL_CLI` 指向本轮构建的可执行文件。X870E 使用 ProArt BIOS 2503 提取的寄存器服务 DXE、98.84.0 SMU 和该 SMU 的分析记录。

```sh
mkdir -p .tmp-codex/tmp
python3 analysis/tools/replay-board-w790-loadline.py --elf "$ORIGINAL_ELF" --windows "$ORIGINAL_WINDOWS_PE" --output .tmp-codex/tmp/w790.json
python3 analysis/tools/replay-board-w890-dual.py "$ORIGINAL_ELF" --check docs/validation/w890-dual-refresh.json
python3 analysis/tools/replay-board-w890-dual-ec.py "$ORIGINAL_ELF" --check docs/validation/w890-dual-ec.json
python3 analysis/tools/replay-tr5-first-apply-fields.py --elf "$ORIGINAL_ELF" --verify-qt-bmp --output .tmp-codex/tmp/tr5-fields.json
python3 analysis/tools/replay-tr5-first-enable.py --elf "$ORIGINAL_ELF" --output .tmp-codex/tmp/tr5-enable.json
python3 analysis/tools/replay-board-z790-tppd.py "$ORIGINAL_ELF" --check docs/validation/six-z790-tppd.json --output .tmp-codex/tmp/z790.json
python3 analysis/tools/check-z790-tppd-cli.py "$OCTOOL_CLI" .tmp-codex/tmp/z790.json --scratch .tmp-codex/tmp
python3 analysis/tools/firmware-granite-shaper-capture-pair.py --dxe "$GRANITE_DXE" --smu "$GRANITE_SMU" --study "$SMU_STUDY" --output .tmp-codex/tmp/pairs.json --examples .tmp-codex/tmp/pairs
```

本轮程序来自 `729b7c8`。Windows 共享核心和原指令报告、Linux GUI 与 CLI 的构建输入、文件校验和、回归输出分别收录在[本机复验记录](validation/r2-platform-local.json)和[集成验证记录](validation/r2-platform-integration.json)。六个平台的真机验收均待进行。

## 第三轮逐项复验

本轮从 `d85b6a9` 继续。下表前四项都在 **Memory / Motherboard → Original board panel → Open board capture…** 导入样本。CLI 使用 `board-panel-decode --file`。两个入口均在共享核心运行模拟事务。表中五块主板的程序地址为原版 Linux ELF 虚拟地址，X870E 的 PEI 地址为固件模块 RVA。

| 平台 | 可导入的输入与原控件 | 可复验的结果 |
|---|---|---|
| W790 | [FAON / EHV Apply](../analysis/fixtures/board-w790-faon-ehv-loadline-apply.json)。`w790_mb::refresh`（`0xa2c390`）从 `0xbc` 的页 0、1 读命令 `0x28`，分别更新 `label_44`（FAON LL）和 `label_45`（EHV LL）。 | 两页初值同为 `0xc880` 时均显示 6。只填 EHV=8，原 `vrm1528::wr_ll2`（`0x3b8610`）先选页 1，再选页 0 写。设备接收后回读为 FAON 8、EHV 6，拒写则仍为 6、6，两次都有 Applied! 提示。[接收与拒写回放](validation/r3-w790-bc-panel.json) |
| W890 | [EHV 低层 EC 捕获](../analysis/fixtures/board-w890-ehv-ec-refresh.json)。`w890_vrm_module::refresh`（`0xa479d0`）由选择器 `0x78e` 绑定 EHV_1.8v_In 的 `comboBox_9..12` 和 `lineEdit_7..9`。 | `vrm1929::return_gamer_values`（`0x3d1190`）在地址 `0xa8`、页 0 执行 14 笔事务。第 5 个返回值的两半分别选择两个 DVID 项，第 6 个值已取回。短回复会中止本组 7 个控件的更新，之前 21 个已更新。[原刷新与异常](validation/r3-w890-78e.json) · [REA](validation/r3-w890-rea.json) |
| WRX90E | [TMC 初值、写入接收与读取](../analysis/fixtures/board-wrx90e-tmc-state.json)。勾选 **Read TMC in EC grid** 并点击 **Simulate first Apply**，先回放 `tr5_mb2::on_pushButton_clicked`（`0x9ce3e0`），再回放原 **CPU → RW ECRAM** 的 `rw_ecram::refreshit`（`0x698c20`）。 | 填 46125 请求写入 bank 3 的 `1c d4`。拒绝高字节后，设备保存 `a5 d4`，独立网格显示 `0xA5`、`0xD4`。主板标签始终为 2400。原网格扫满 256 字节才发布，若在 `0x70` 等待，已取得的 TMC 两字节仍在本轮结果中标为未发布。[12 组回放与格式器](validation/r3-wrx90-tmc.json) · [REA](validation/r3-wrx90-tmc-rea.json) |
| TRX50 | [带整页刷新的第一枚 Apply](../analysis/fixtures/board-trx50-first-apply-full-refresh.json) 和 [独立刷新等待](../analysis/fixtures/board-trx50-full-refresh-wait.json)。与 WRX90E 共用 `tr5_mb2::refresh`（`0x9cd670`）。 | 提示后先更新两个时钟，再提交其余 14 个标签，最后读取 Enable，共 17 个控件。样本中 Enable 请求为开，回读为关。FD0 等待时只有 CLK1 更新，界面保留先前捕获的 CLK0 和后续字段。14 个编辑框保留输入。[19 组原刷新](validation/r3-trx50-full-refresh.json) · [REA](validation/r3-trx50-full-refresh-rea.json) |
| Z790 | **Intel Controls → Memory timings → Open snapshot…** 或 `intel-memory-decode --file`。打开 [kmod tPPD 快照](../analysis/fixtures/z790-kmod-tppd-simulated.json)。 | `intel_memtime::timings_adl`（`0x8aa9e0`）使用 `Read_MMIO`（`0x36ef70`）。只有首个完整 64 位状态字等于 1，格式器才采用回字的位 23:20。等待、缺失回字、确认的零及附有故障诊断的模拟载荷分别报告。[原指令与失败分支](validation/r3-z790-kmod-tppd.json) · [快照语义](intel-memory.md) |
| X870E | **AMD tuning → SMU / curves → Compare HOB and PM table…**。可选单个 HOB 或 HOB 列表、PM 版本和第 0–17 行。参见[参考板输入及 CLI 用法](amd-granite-map-binding.md)。 | ASUS ProArt X870E-CREATOR WIFI BIOS 2503 / SMU 98.84.0。PEI 消费函数 `0x1f7b` 使用首个匹配 GUID。目标 1 的本地核 7 在单、双目标下分别落在 PM 槽 7、15，第 2 行偏移为 `0x510`、`0x570`。两份文件逐字相同仍可对应不同的 SMU 命令序号。物理核心和同次启动配对均待独立样本。[固件哈希、REA 与回放](validation/r3-x870e-hob-pm.json) |

以下命令使用随源码提供的模拟文件。W790 的显式空字符串清空 FAON 编辑框。X870E 的 HOB 列表含两个相同 GUID，当前顺序选中偏移 `0x250` 的记录。

```sh
octool-cli board-panel-decode --file analysis/fixtures/board-w790-faon-ehv-loadline-apply.json --faon-ll "" --ehv-ll 8
octool-cli board-panel-decode --file analysis/fixtures/board-w890-ehv-ec-short.json
octool-cli board-panel-decode --file analysis/fixtures/board-wrx90e-tmc-state.json --read-tmc-grid
octool-cli board-panel-decode --file analysis/fixtures/board-trx50-first-apply-full-refresh.json --enable on
octool-cli intel-memory-decode --file analysis/fixtures/z790-kmod-tppd-simulated.json
octool-cli amd-core-status-decode --hob-list analysis/fixtures/granite-hob-pm-target1.hoblist --pm-version 0x620105 --pm-file analysis/fixtures/granite-hob-pm-target1.pm --pm-row 2
```

原始回放比较还覆盖两个 Intel 工作站平台互换输入、两块 TR5 的共用控件与独立 bank 状态、kmod 完成状态、错误的 PM 版本和截断文件。完整运行方法及原件 SHA-256 随[跨平台验证记录](validation/r3-boundary-crosscheck.json)提供。

### 用原件重跑第三轮

`ORIGINAL_ELF` 为上文原版 Linux 应用，`ORIGINAL_WINDOWS_PE` 为同版本 Windows 应用。`FW` 为 ProArt 2503 的原始模块所在目录，`STUDY` 为配套 SMU、MP5 反汇编所在目录。脚本按 SHA-256 核对输入。

```sh
out=.tmp-codex/r3-replay
mkdir -p "$out"
python3 analysis/tools/replay-w790-bc-panel.py --elf "$ORIGINAL_ELF" --windows "$ORIGINAL_WINDOWS_PE" --check docs/validation/r3-w790-bc-panel.json --output "$out/w790.json"
python3 analysis/tools/replay-w890-78e.py "$ORIGINAL_ELF" --check docs/validation/r3-w890-78e.json --output "$out/w890.json"
python3 analysis/tools/replay-wrx90-tmc.py --elf "$ORIGINAL_ELF" --output "$out/wrx90e.json"
python3 analysis/tools/replay-trx50-full-refresh.py --elf "$ORIGINAL_ELF" --output "$out/trx50.json"
python3 analysis/tools/replay-z790-kmod-tppd.py "$ORIGINAL_ELF" --check docs/validation/r3-z790-kmod-tppd.json --output "$out/z790.json"
python3 analysis/tools/firmware-granite-hob-pm-r3-consumer.py \
  --producer "$FW/uefi-granite-core-status-producer.bin" --consumer "$FW/uefi-granite-core-status-consumer.bin" \
  --allocator "$FW/uefi-granite-core-status-allocator.bin" --smu "$FW/smu-62-54-body.bin" \
  --mp5 "$FW/mp5-62-54-body.bin" --smu-study "$STUDY/smu/smu-study.json" --mp5-study "$STUDY/mp5/smu-study.json" \
  --output "$out/x870e.json" --examples "$out/hob-pm"
python3 analysis/tools/check-r3-platform-cli.py --cli "$OCTOOL_CLI" --reports "$out" \
  --x870e "$out/hob-pm" --scratch "$out/cli-tmp" --output "$out/linux-cli.json"
```

发行程序从本地提交 `0622f9e` 构建。产品 CLI 与上述六份原报告逐例对照共 112 项，Windows 原生探针对共享核心另做了 99 次跨平台比较。两套 Qt（5.15.13、5.15.18）各通过 284 项回归。交付目录为 `dist/six-platform-panel-r3-0622f9e/`，内含 Linux 桌面程序、CLI、15 份样本、使用说明及 SHA-256 清单。[本地原指令与共享核心记录](validation/r3-platform-local.json) · [Linux 核心、CLI 与 GUI 集成记录](validation/r3-platform-integration.json)

## 第四轮双线复验

W790、W890、WRX90E、TRX50 的 JSON 统一从 **Memory / Motherboard → Original board panel → Open board capture…** 导入，CLI 为 `octool-cli board-panel-decode --file`。写入接收、选页、返回字和先前控件值都取自该次捕获。[12 条轨道的函数、回放数、模拟数与证据](validation/r4-platform-summary.md)

| 平台 | Track A 样本及可见结果 | Track B 样本及可见结果 |
|---|---|---|
| W790 | FAON 的 3072 写入后显示 3071。EHV 拒绝写入 7，仍显示原字的低 12 位 1073。另一个样本让 EHV 选页失败，第二次写留在 FAON 页，回读为 456、1110。对应编辑框 `lineEdit_22/23` 与标签 `label_46/47`。[两路 OCP](../analysis/fixtures/board-w790-faon-ehv-ocp-apply.json) · [拒绝选页](../analysis/fixtures/board-w790-faon-ehv-ocp-rejected-select.json) | PCH_V082、PCH_V105、VNN Main 最终显示 820、1090、1040。首行体现 Linux 偏移回绕，第二行体现拒写后的回读。`source_build` 可选择 `linux-1506` 或 `windows-1506`。[三路电压 Apply](../analysis/fixtures/board-w790-rails-apply.json) |
| W890 | `0x78f` 在 `0xac` 读取两页。先更新 MC_VDD0 的 7 个控件，再更新 MC_VDD1 的 7 个控件。可分别从已经解出的两行值或 24 笔 EC 事务开始。[两行值](../analysis/fixtures/board-w890-vrm-mc-refresh.json) · [EC 事务](../analysis/fixtures/board-w890-vrm-mc-ec-refresh.json) | 构造器对 B4 的状态回复为 `0xe0`，四个选择器的实际地址为 `a0/b0/b4/ac`，五个控件被隐藏。轨迹终止在首次 refresh 调用。[主板地址探测](../analysis/fixtures/board-w890-vrm-address-probe.json) |
| WRX90E | 1405 固件样本请求槽 5 的 `0x0180`。活动值起始 `0x0170`，模拟一次服务后为 `0x0178`，队列仍为 `0x0180`，独立 EC 网格显示 `01 80`，主板标签仍为 2400。[TMC 固件队列](../analysis/fixtures/board-wrx90e-tmc-firmware-1405.json) | D2 返回 `0x81`，原窗口隐藏 `label_45` 和 `d1_6`。6C 返回 `0x00`，低五位清零，负载线设备选 `0xac/0xb0`。两笔探测有各自的返回位置。[两笔构造器探测](../analysis/fixtures/board-wrx90e-constructor-probes.json) |
| TRX50 | 步长 C0 写入被拒，C2 写入 `0x0060`。随后 CLK1 选页被拒，沿旧页读为 400，CLK0 读为 200。两枚 Apply 对手工时钟文本的处理与步长初始化分别保留。[步长初始化与双时钟回读](../analysis/fixtures/board-trx50-clocks-init-refresh.json) | 第二枚 Apply 先尝试两路负载线写入，弹出 `Applied!` 后从同一组模拟设备整页刷新。等待中的读操作保留尚未更新的标签。[第二枚 Apply 的整页刷新](../analysis/fixtures/board-trx50-loadline-apply-full-refresh.json) |
| Z790 | **Intel Controls → Memory timings → Open snapshot…** 与 `intel-memory-decode --file` 读出四个独立缓冲值 25、11、64、57。样本的 `set_text_observed=false`，保留整页尚未观察到发布的状态。[四笔 MMIO](../analysis/fixtures/z790-adl-mmio-rows-simulated.json) | 用同一入口导入 ADL Times 快照，目标 3 的 `TCL/tRCD/tRP/tRAS` 显示 53、85、57、326。两次索引 `0x07` 取自不同回复。[四笔邮箱请求](../analysis/fixtures/z790-adl-primary-simulated.json) |
| X870E | **AMD tuning → SMU / curves → Compare HOB and PM table…**。选择 PM `0x620105`、**Per firmware target**、第 11 行。目标 1 落在槽 0，偏移 `0x720` 的原始字为 `0x4631d500`。[单目标 HOB](../analysis/fixtures/granite-hob-pm-target1.hob) · [匹配布局的 PM 文件](../analysis/fixtures/granite-hob-pm-target1.pm) | 在同页点击 **Compare APOB descriptor HOB…**，先打开 HOB 列表再选容器。样本中首描述符偏移 8，支持字节 `0x80`，地址 `0x0000000100310000`，声明长度 `0xffffffff`，文件实际 488 字节。配对结果的 `same_boot_verified` 为 false。[APOB 描述符 HOB 列表](../analysis/fixtures/granite-apob-pair-r4.hoblist) · [独立容器](../analysis/fixtures/granite-apob-pair-r4.apob) |

W890 的 MC 捕获兼容既有 EC 参数名。例如恢复事务 `Wr_ECRAM(0,4,2)` 在原指令中的参数为寄存器 0、物理 bank 4、值 2。MC 样本沿用 `bank: 0, index: 4` 表示这两个位置。新地址探测样本使用显式 `register`、`bank` 字段，示例在物理 bank 0 写寄存器 `0x28/2/3/0`，随后读寄存器 1。[MC 样本](../analysis/fixtures/board-w890-vrm-mc-ec-refresh.json) · [地址探测样本](../analysis/fixtures/board-w890-vrm-address-probe.json)

以下 CLI 示例均从源码根目录运行。X870E 的 HOB 内存地址仅用于显示，比较所用字节来自命令指定的文件。

```sh
octool-cli board-panel-decode --file analysis/fixtures/board-w790-faon-ehv-ocp-apply.json --faon-ocp 3072 --ehv-ocp 7
octool-cli board-panel-decode --file analysis/fixtures/board-w790-rails-apply.json --pch-v082 2100
octool-cli board-panel-decode --file analysis/fixtures/board-w890-vrm-mc-ec-refresh.json
octool-cli board-panel-decode --file analysis/fixtures/board-wrx90e-tmc-firmware-1405.json --read-tmc-grid
octool-cli board-panel-decode --file analysis/fixtures/board-trx50-clocks-init-refresh.json
octool-cli board-panel-decode --file analysis/fixtures/board-trx50-loadline-apply-full-refresh.json --vcore0 2 --vcore1 7
octool-cli intel-memory-decode --file analysis/fixtures/z790-adl-mmio-rows-simulated.json
octool-cli intel-memory-decode --file analysis/fixtures/z790-adl-primary-simulated.json
octool-cli amd-core-status-decode --file analysis/fixtures/granite-hob-pm-target1.hob --pm-version 0x620105 --pm-file analysis/fixtures/granite-hob-pm-target1.pm --pm-target-row 11
octool-cli amd-topology-decode --file analysis/fixtures/granite-apob-pair-r4.apob --descriptor-hob analysis/fixtures/granite-apob-pair-r4.hoblist
```

### 用原件重跑第四轮

X870E Track B 还复核了 **AMD tuning → SMU / curves → Compare with MP5 table…** 和 **Compare with host configuration…**。CLI 使用 `amd-curve-shaper-preview --smu-local LOCAL --mp5-file TABLE --host-config HOST`。主机文件可为原上传前缀 `0x594` 或完整分配 `0x598/0x59c`，MP5 表为 60 字节。两份独立捕获可以 15 项全部吻合且主机前缀不同，结果仍保留 `same_boot_verified=false`。原始输入的解包命令见第二轮。 [第二轮逐项复验](#第二轮逐项复验) · [本轮固件反例](validation/r4-x870e-shaper-boundary.json) · [CLI 长度与错配核验](validation/r4-x870e-shaper-cli.json)

各回放器的输入、输出选项可用 `--help` 查看。W790 使用两份原应用，WRX90E 的固件回放还需要原版 1405 CAP。X870E 的输入固定到 ProArt BIOS 2503 的 SMU、MP5、反汇编清单和两个 DXE。完整 Linux CLI 输入断言使用仓库内的样本。[CLI 断言脚本](../cli/test_r4_platforms.py)

| 平台 | Track A 回放器 | Track B 回放器 |
|---|---|---|
| W790 | [0x46 两路 OCP](../analysis/tools/replay-r4-w790-faon-ehv-ocp.py) | [三路 EC 电压 Apply](../analysis/tools/replay-r4-w790-rail-apply.py) |
| W890 | [0x78f 双行刷新](../analysis/tools/replay-r4-w890-78f.py) | [B4 探测及地址重映射](../analysis/tools/replay-r4-w890-address-probe.py) |
| WRX90E | [主机与 8051 槽 5](../analysis/tools/replay-r4-wrx90-tmc-firmware.py) | [两笔构造器探测](../analysis/tools/replay-r4-wrx90-constructor-probes.py) |
| TRX50 | [步长设置、两路回读和备用窗口](../analysis/tools/replay-r4-trx50-clocks.py) | [第二枚 Apply 与整页刷新](../analysis/tools/replay-r4-trx50-second-apply.py) |
| Z790 | [四行 MMIO 读取](../analysis/tools/replay-r4-z790-adjacent-mmio.py) | [ADL Times 四笔邮箱读取](../analysis/tools/replay-r4-z790-primary.py) |
| X870E | [每目标 12 行 PM](../analysis/tools/firmware-granite-r4-target-rows.py) | [两个 DXE 的 APOB 选择](../analysis/tools/replay-r4-x870e-apob-pair.py) |

## 第五轮双线复验

板型捕获从 **Memory / Motherboard → Original board panel → Open board capture…** 打开，也可用 `octool-cli board-panel-decode --file FILE`。捕获决定打开哪种原窗口，以及可编辑的原控件。`--panel-edit CONTROL=VALUE` 可重复，用于重放当前捕获支持的编辑框或下拉索引。表中的拒写、EC 等待和时钟读数均由文件给出。[CLI 入口断言](../cli/test_r5_platforms.py) · [原指令、样本与 R6 交接](validation/r5-platform-summary.md)

下列入口随 `fac7eea` 在真实 Linux CLI 和 Qt 5.15.13 的 XCB 控件中复核。CLI 的 965 个 R5 子进程含普通文件导入、命令行编辑和六批逐项差分。GUI 从控件的文件加载入口核对导入后的状态和下一次操作，6 个功能用例及初始化、清理全部通过。[真实 CLI 子进程](validation/r5-cli.json) · [XCB 面板与控件检查](validation/r5-gui-integration.json)

| 平台 | Track A 的入口与样本结果 | Track B 的入口与样本结果 |
|---|---|---|
| WRX90E | `first-apply` 识别完整型号 `Pro WS WRX90E-SAGE SE` 和 `tmc_firmware_1405`。运行样本给 Timer0 六次中断，产生四次分派、两次服务和一次显式加减写，活动字为 `0x0164`，排队目标为 `0x0180`。初始化样本可单独查看六个通道字节。[运行与服务](../analysis/fixtures/board-wrx90e-tmc-runtime-1405.json) · [通道初始化](../analysis/fixtures/board-wrx90e-tmc-init-1405.json) | Windows `tr5_mb2` 的 **Apply BCLK** 接受 CLK1/CLK0 独立输入。样本中 CLK1 设置被拒，随后两路读回显示 102.1 和 93.75。Linux 同一元对象槽进入 `closeEvent`。另一份样本在写 Enable 的第二笔 `5c` 时等待，第一笔 `58` 已生效，尚未显示 `Applied!`。[两个时钟](../analysis/fixtures/board-wrx90e-mb2-apply-bclk-windows.json) · [Enable 部分写](../analysis/fixtures/board-wrx90e-enable-write-pending.json) |
| W790 | `vcore-fivra-ocp-apply` 用 `lineEdit_14/15` 编辑 `0xbe` 两页的 `0x46`。在同一模拟位置切换 EC bank，`label_26` 在 Windows 显示 2868，切换为 `source_build=linux-1506` 显示 564。缺少高字节的样本保留旧标签 71、72 和已经弹出的通知。[两版读数](../analysis/fixtures/board-w790-vcore-fivra-ocp-windows.json) · [缺高字节](../analysis/fixtures/board-w790-vcore-fivra-ocp-short.json) | `faon-ehv-combined-apply` 按 `lineEdit_20..23` 顺序操作 `0xbc` 两页。首笔选页失败的样本将 F2 写到页 1、`0x28` 写到页 0，四个标签为 7、8、701、802。另一份样本在索引 13 中止，保留四个旧标签。[四框合并 Apply](../analysis/fixtures/board-w790-faon-ehv-combined-apply.json) · [短 F2](../analysis/fixtures/board-w790-faon-ehv-combined-short-f2.json) |
| W890 | `vrm-mc-apply` 捕获展示独立 VRM 窗口中的 MC 行。三个编辑框和四个下拉分别决定本行向 `0x80` 送出的数据，`0xac` 的独立回复供刷新使用。MC0 样本写出 DVID `0xe9`，回显 `comboBox_19/20` 为 4、3。短块保留已完成的写入。[独立读写](../analysis/fixtures/board-w890-vrm-mc-apply.json) · [刷新短块](../analysis/fixtures/board-w890-vrm-mc-apply-short.json) | 主板 `board-ocp-apply` 样本四行显示 1、62004、3、4。第二个 OCP 回字中断时保留全部旧标签。独立窗口 `vrm-vmin-apply` 的样本向 `0x80` 写字 256，刷新从 `0xa4` 读取。[主板 OCP](../analysis/fixtures/board-w890-ocp-apply.json) · [缺回字](../analysis/fixtures/board-w890-ocp-short.json) · [独立窗口 VMin](../analysis/fixtures/board-w890-vrm-vmin-apply.json) |
| TRX50 | 备用 `tr5_mb` 的 `manual-bclk-apply` 捕获使用小写 `trx50` 和原菜单的备用路由条件。样本在手工操作结束后仍显示编辑值 125、160，显式刷新后变成 124.224、160。含大写 `TRX50` 的正常板名优先进入 `tr5_mb2`。[手工改频](../analysis/fixtures/board-tr5-manual-bclk.json) · [拒写](../analysis/fixtures/board-tr5-manual-bclk-refused.json) · [内部 FCH](../analysis/fixtures/board-tr5-manual-bclk-internal.json) | `tr5_mb2` 第二枚 `loadline-apply` 到第二路 `word-status` 时，模拟器已接受第一路、拒绝第二路，`label_20` 仍为 `old LL0`，尚未弹窗。两块 TR5 主板共用此入口。[第二通道写等待](../analysis/fixtures/board-trx50-loadline-write-wait.json) |
| Z790 | **Intel Controls → Memory timings → Open snapshot…** 或 `intel-memory-decode --file`。前五行依次为 5、2、2、98、31。`trefsbrd` 的 MMIO 和 ADL Times 邮箱读数分别为 144 和 18。若第六次 MMIO 读取仍在等待，五个值仅保留在格式器缓冲区。[两种来源](../analysis/fixtures/z790-adl-reset-rows-simulated.json) · [第六读等待](../analysis/fixtures/z790-adl-reset-rows-wait-simulated.json) | 在 **Original board panel** 打开 `tvb-write`，索引 17 的 bit 3 SET 被拒，bit 4 SET 被接受，最后提示 `Applied!`。截断输入可让第一笔生效，第二笔等待。独立 `tvb-report` 捕获保留原标签 `TVB VMax Sress Disabled`，展示未确认回字。[双 SET](../analysis/fixtures/z790-tvb-write.json) · [中断](../analysis/fixtures/z790-tvb-write-truncated.json) · [独立报告](../analysis/fixtures/z790-tvb-report.json) |
| X870E | **AMD tuning → PM telemetry → Open PM snapshot...** 或 `amd-pm-decode --file`。第 295 字包含 `44 43 20 20`，即固件软件标签 `DC` 后跟两个空格。目标 1 在紧凑表中占槽 0，行 8 的字节偏移为 `0x714`。第二次采集经过零时间差分支，沿用旧源值。**Compare HOB and PM table…** 也可按目标和行取表字。[PM 生产者样本](../analysis/fixtures/x870e-pm-producers-r5.json) · [目标 1 的 HOB](../analysis/fixtures/granite-hob-pm-target1.hob) · [目标表](../analysis/fixtures/granite-hob-pm-target1.pm) | **AMD tuning → SMU / curves → Compare with MP5 table…** 接受一份 SMU 本地镜像和 60 字节的 MP5 表。样本有 7/15 个点相同，五档匹配掩码为 `[7,7,1,0,0]`。假设起始表未知且本轮正序发送，完整写入档数可以为 0、1 或 2。`same_boot_verified` 与 `mp5_commit_verified` 均为 false。[SMU 本地压缩输入](../analysis/fixtures/granite-shaper-upload-local.qz) · [MP5 半档样本](../analysis/fixtures/granite-shaper-mp5-partial-r5.bin) |

W790 的 `vrm-second-apply` 可在一次操作中联动前四个 `0xbe` 编辑和后四个 `0xbc` 编辑。样本的八个标签依次为 7、6、127、490、2、8、701、802。短 F2 样本展示第一台设备已经接受的写入，通知尚未出现。另一份样本在八项 Apply 发出通知后卡在刷新，保留八个旧标签。[八框 Apply](../analysis/fixtures/board-w790-vrm-second-apply.json) · [写入阶段短 F2](../analysis/fixtures/board-w790-vrm-second-short-f2.json) · [提示后等待读回](../analysis/fixtures/board-w790-vrm-second-refresh-wait.json)

X870E 的 **AMD tuning → SMU / curves → Compare APOB descriptor HOB…** 仍先选 HOB 列表，再选独立 APOB 容器。截断样本的首个匹配 GUID 在偏移 8，声明记录长 40 字节，实得 36 字节。`descriptor_prefix` 中已能看到支持字节 128 和声明大小 `0xffffffff`，64 位指针只到一半，故 `pointer=null`。旧的 `error=-22`、`descriptor_found=false` 仍保留，`same_boot_verified=false`。完整 GUID 之前的残损记录不能用后方任意字节补齐。[短 HOB](../analysis/fixtures/granite-apob-prefix-pointer-short-r5.hoblist) · [独立 APOB 容器](../analysis/fixtures/granite-apob-pair-r4.apob) · [两份 DXE 的观察边界](validation/r5-x870e-adversarial.json)

在源码根目录运行下列示例。W890 只能向所选 MC 行提供该行控件，GUI 与 CLI 随后均按刷新回复更新可见值。[控件和返回值断言](../cli/test_r5_platforms.py)

```sh
octool-cli board-panel-decode --file analysis/fixtures/board-wrx90e-tmc-runtime-1405.json
octool-cli board-panel-decode --file analysis/fixtures/board-w790-faon-ehv-combined-short-f2.json --faon-ll "" --faon-ocp 301
octool-cli board-panel-decode --file analysis/fixtures/board-w790-vrm-second-apply.json --panel-edit lineEdit_23=1234
octool-cli board-panel-decode --file analysis/fixtures/board-w890-vrm-mc-apply.json --panel-edit comboBox_19=6 --panel-edit lineEdit_13=1200
octool-cli board-panel-decode --file analysis/fixtures/board-tr5-manual-bclk.json
octool-cli intel-memory-decode --file analysis/fixtures/z790-adl-reset-rows-wait-simulated.json
octool-cli board-panel-decode --file analysis/fixtures/z790-tvb-write.json --panel-edit lineEdit_2=bad
octool-cli amd-pm-decode --file analysis/fixtures/x870e-pm-producers-r5.json
octool-cli amd-topology-decode --file analysis/fixtures/granite-apob-pair-r4.apob --descriptor-hob analysis/fixtures/granite-apob-prefix-pointer-short-r5.hoblist
```

将原 SMU 镜像解入项目的临时目录后，可以直接核对五档掩码。`--smu-local` 对应解压后的 SMU 本地镜像，`--mp5-file` 对应 60 字节设备接收表。[逐档 CLI 差分](../analysis/tools/check-r5-x870e-shaper.py)

```sh
python3 -c "from pathlib import Path; import zlib; p=Path('.tmp-codex/tmp'); p.mkdir(parents=True, exist_ok=True); b=Path('analysis/fixtures/granite-shaper-upload-local.qz').read_bytes(); (p/'r5-smu-local.bin').write_bytes(zlib.decompress(b[4:]))"
octool-cli amd-curve-shaper-preview --smu-local .tmp-codex/tmp/r5-smu-local.bin --mp5-file analysis/fixtures/granite-shaper-mp5-partial-r5.bin
```

### 用原件重跑第五轮

每份回放器从固定版本的原应用或固件取指令，`--check docs/validation/r5-平台-轨道-rea.json` 对比归档。WRX90E A 的输入是华硕 1405 CAP，TRX50 A 的 Windows 文件参数名为 `--pe`。X870E B 分别读取 SMU、MP5 的原镜像及其反汇编清单。[原件 SHA-256、样例及独立审计](validation/r5-platform-summary.md#并行分工与验证)

| 平台 | Track A 原件回放器 | Track B 原件回放器 |
|---|---|---|
| WRX90E | [8051 中断、初始化与活动字](../analysis/tools/replay-r5-wrx90-a.py) | [两版 Enable 及 Windows 主窗口 BCLK](../analysis/tools/replay-r5-wrx90-b.py) |
| W790 | [VCore/FIVRA OCP 和两版 bank 读取](../analysis/tools/replay-r5-w790-a.py) · [前序选页](../analysis/tools/replay-r5-w790-vcore-pages.py) | [四个 0xbc 编辑](../analysis/tools/replay-r5-w790-b.py) · [两个控制器的完整八框 Apply](../analysis/tools/check-r5-w790-adversarial.py) |
| W890 | [MC 双行按钮、独立写字与刷新](../analysis/tools/replay-r5-w890-a.py) | [主板 OCP 与独立窗口 VMin](../analysis/tools/replay-r5-w890-b.py) |
| TRX50 | [双版本备用菜单、手工 Apply 与独立刷新](../analysis/tools/replay-r5-trx50-a.py) | [第二枚 Apply 的六种 EC 等待](../analysis/tools/replay-r5-trx50-b.py) |
| Z790 | [MMIO 整页与 ADL Times 邮箱](../analysis/tools/replay-r5-z790-a.py) | [B7 索引 17、18 与独立 TVB 报告](../analysis/tools/replay-r5-z790-b.py) |
| X870E | [逐目标行 8 生产者与公共字 295](../analysis/tools/replay-r5-x870e-a.py) | [SMU 五档发送与 MP5 逐字接收](../analysis/tools/replay-r5-x870e-b.py) · [两份 DXE 的 HOB 前缀反例](../analysis/tools/check-r5-x870e-adversarial.py) |

```sh
python3 analysis/tools/replay-r5-wrx90-a.py --cap "$WRX90E_1405_CAP" --check docs/validation/r5-wrx90-a-rea.json
python3 analysis/tools/replay-r5-trx50-a.py --elf "$ORIGINAL_ELF" --pe "$ORIGINAL_WINDOWS_TOOL" --check docs/validation/r5-trx50-a-rea.json
```

要复验 W790 八框的十进制输入边界，可在 64 位 Windows 上对照原 ELF 和随原 Windows 应用附带的 Qt5Core.dll。该命令逐项比较两个原函数的返回值。[Qt 转换检查](../analysis/tools/check-r5-w790-adversarial.py)

```powershell
python analysis/tools/check-r5-w790-adversarial.py --elf $env:ORIGINAL_ELF --qt-core $env:ORIGINAL_QT5CORE_DLL
```

## 第六轮双线复验

在 **Memory / Motherboard → Original board panel → Open board capture…** 选择主板 JSON。CLI 对应 `octool-cli board-panel-decode --file FILE`，可用 `--panel-edit 控件名=值` 代入另一组编辑值或下拉索引。Z790 时序使用 **Intel Controls → Memory timings → Open snapshot…** 或 `intel-memory-decode --file`。X870E 使用 **AMD tuning → PM telemetry → Open PM snapshot...** 或 `amd-pm-decode --file`。以下数值均来自对应的模拟输入。[新增 CLI 断言](../cli/test_r6_platforms.py) · [R6 原件与回放计数](validation/r6-platform-summary.md)

冻结版在无网 Ubuntu 以普通用户和空 XDG 配置运行 Qt 5.15.13/XCB。六个平台各经一次真实 Qt 文件选择器打开样本，并核对加载后的控件、编辑或 Apply 状态。终端路径另由 4,036 个 R6 子进程复验。[六平台 GUI 选择与显示](validation/r6-gui-integration.json) · [CLI 的 42 个普通用例与 3,994 次差分](validation/r6-cli.json)

| 平台 | Track A 的操作与可见值 | Track B 的操作与可见值 |
|---|---|---|
| WRX90E | 在 `first-apply` 的 `tmc_peripherals_1405` 样本中，第 2 页索引为 `0x24`，缓存为 `0x0325`，已排队目标仍为 `0x0151`，活动字为 `0x0150`。调度器样本另走 `F8A5.bit4`。[第 2 页读写](../analysis/fixtures/r6-wrx90-indexed-writes-1405.json) · [独立调度请求](../analysis/fixtures/r6-wrx90-scheduled-index-1405.json) | `mb2-apply-bclk` 的两次 FCH 读数给出索引 5 和分数 3，CLK1 显示 97.1875，隐藏的 CLK0 保留 87.25。普通刷新样本显示 100.938 并清除门控。分数读仍在等待时，旧 CLK1 保留 144.125。[Apply](../analysis/fixtures/r6-wrx90-b-fch-apply.json) · [首次刷新](../analysis/fixtures/r6-wrx90-b-fch-refresh.json) · [第二读中断](../analysis/fixtures/r6-wrx90-b-fch-pending.json) |
| W790 | 在独立 VRM 窗口的 FIVRA 编辑框 `lineEdit_6` 输入 `1.25` 后 Apply，FIVRA 与 EHV `lineEdit_9` 都显示 1.25。如果后组短读，FAON 和 EHV 保留旧编辑值。[独立窗口 Apply](../analysis/fixtures/r6-w790-vrm-loadline-apply.json) · [后组读数不足](../analysis/fixtures/r6-w790-vrm-loadline-short.json) | `mc-vccd-apply` 样本的 `label_12` 为 1220。将 `lineEdit_5` 改为 1189，步进写入后的实际回读为 1180。另可单独刷新得到 1200，或观察提示后的短读保留 `old MC_VCCD`。[正常步进](../analysis/fixtures/r6-w790-mc-vccd-apply.json) · [只刷新](../analysis/fixtures/r6-w790-mc-vccd-refresh.json) · [缺高字节](../analysis/fixtures/r6-w790-mc-vccd-short.json) |
| W890 | `board-vcore2-refresh` 正常样本的 `label_9/18` 为 3400、250，共 19 次 Qt setter。随后 AC 短块可使 B0 的 3400 仅留在已返回值中，两个标签仍为 `prior B0`、`prior AC`，更新次数为 0。[完整刷新](../analysis/fixtures/r6-w890-vcore2-refresh.json) · [AC 短块](../analysis/fixtures/r6-w890-vcore2-ac-short.json) | `vrm-rail-apply` 的 FAON 行从 `lineEdit_10` 取 500，向 `0x80` 写 VMin 字 256，从 A4 读回。将编辑改为 750，写出的字为 384。EHV 短回复样本在 `Applied!` 后停于 21 个已更新控件。[FAON 七项控制](../analysis/fixtures/r6-w890-rail-apply.json) · [EHV 短回复](../analysis/fixtures/r6-w890-rail-short.json) |
| TRX50 | 备用窗口 `fallback-power-refresh` 的首路 Vcore、偏移为 870、0，三个负载线标签为 1、8、7。供电读取缺字节时，时钟框已更新为 102，Vcore 仍为旧值。正常 DMI 的另一个窗口可查看拒选页后的第二枚 Apply。[备用供电刷新](../analysis/fixtures/r6-trx50-fallback-power.json) · [供电短读](../analysis/fixtures/r6-trx50-fallback-power-short.json) · [主窗独立两页](../analysis/fixtures/r6-trx50-mb2-paged-apply.json) | 在 `fallback-vrm-apply` 把 `lineEdit_13` 改为 2。界面能看到 `lineEdit_15` 实际从前者取值，`0xa0` 页 1 的 `0x28` 字变为 51395。等待样本中 AMD 路已写出零，EC 模式仍为 0，尚未分派刷新。[八框与原文本来源](../analysis/fixtures/r6-trx50-fallback-vrm-apply.json) · [等待中的部分写入](../analysis/fixtures/r6-trx50-fallback-vrm-wait.json) |
| Z790 | 时序窗口的六个新增 MMIO 项从 tAONPD 到 tREFIx9，样本依次显示 11、1365、130、6、11、57。独立的 tREFi 两行显示 214375、69664。读 tXSDLL 挂起时，已有数值保留在缓冲区，界面仍待更新。[时序与双源](../analysis/fixtures/r6-z790-refresh-rows.json) · [第十二读等待](../analysis/fixtures/r6-z790-refresh-wait.json) | 在原主板面板的 `ocmb-ratio-write` 中切换索引 5、6，可观察第二编辑框的显隐。逐核样本拒写后有 `Applied!`。选核样本的非法文字选中核心 0。独立 `ocmb-ratio-read` 报告样本显示 41.75。[逐核](../analysis/fixtures/r6-z790-ocmb-bulk.json) · [选核](../analysis/fixtures/r6-z790-ocmb-selected.json) · [单独报告](../analysis/fixtures/r6-z790-ocmb-report.json) · [短系统读取](../analysis/fixtures/r6-z790-ocmb-short.json) |
| X870E | PM 窗口的模型样本显示两个重建阶段及 9 个排序坐标。恢复等待样本中，目标 0 已恢复，目标 1 的目录槽 `0x26` 停住。`same_boot_verified` 与 `mp5_commit_verified` 均为 false。[模型矩阵](../analysis/fixtures/r6-x870e-context-model.json) · [保存目录等待](../analysis/fixtures/r6-x870e-context-wait.json) | 完整样本的公共字 288、289、294 原始整数依次为 0、16777217、0，第 294 字对应的三个内部浮点镜像均为 42。短表保留第 294 字已捕获的 `cd ab` 两字节，完整字为 null，同时报告整表截断。[公共字与固件生产者](../analysis/fixtures/r6-x870e-common-services.json) · [截断前缀](../analysis/fixtures/r6-x870e-common-prefix.json) |

两份 WRX90E 补充样本可在同一入口分别看启动 GPIO 和 Timer0。正常初始化样本的 `gpio_04/34/64` 为 `0x20/0x43/0xDF`，其中 `0x43` 是输入原值。借用 Timer0 样本的输入重载给出 65,536 次计数，注入溢出时的余数为 7。物理引脚、单位及毫秒周期仍待证。[GPIO 配置](../analysis/fixtures/r6-wrx90-startup-gpio-1405.json) · [Timer0 借用](../analysis/fixtures/r6-wrx90-timer-borrow-1405.json)

W890 的四目标构造样本为每个对象提供各自从 `0x80` 获得的模式。FAON 写出的 VMin 字仍为 256，随后刷新可在 VCore 的两个编辑框分别读到 500、1000。[四个独立模式的完整输入](../analysis/fixtures/r6-w890-rail-modes.json)

备用 TRX50 窗口另有两份 AMD SMBus 状态寄存器输入。两者都在 `0x6c` 存在时操作 `lineEdit_11`。原代码在 done 位域 `[4:1]` 等于 1 后再读一次，若就绪状态消失便重发传输。25 次重查失败可导致 26 次实际发起。完整输入分别指定选页和写字的 busy、done 状态字节及被拒绝的发起次数。另一份输入只给出等待前缀，可逐笔观察哪些写入已发出、何时还在等下一次状态。[AMD 逐次状态](../analysis/fixtures/r6-trx50-fallback-amd-status.json) · [AMD 状态截断](../analysis/fixtures/r6-trx50-fallback-amd-pending.json)

给 X870E 导入独立 HOB 和原始 PM 字节时，在 **AMD tuning → SMU / curves** 选择 PM 版本、**Per firmware target** 和目标行，再用 **Compare HOB and PM table…** 依次打开两个文件。下列样本的三个公共字均为零，`same_boot_verified` 仍为 false。[目标 1 的 HOB](../analysis/fixtures/granite-hob-pm-target1.hob) · [对应布局的原始 PM 字节](../analysis/fixtures/granite-hob-pm-target1.pm)

在源码根目录可运行以下示例。

```sh
octool-cli board-panel-decode --file analysis/fixtures/r6-wrx90-indexed-writes-1405.json
octool-cli board-panel-decode --file analysis/fixtures/r6-w790-vrm-loadline-apply.json --panel-edit lineEdit_6=1.25
octool-cli board-panel-decode --file analysis/fixtures/r6-w890-rail-apply.json --panel-edit lineEdit_10=750
octool-cli board-panel-decode --file analysis/fixtures/r6-trx50-fallback-vrm-apply.json --panel-edit lineEdit_13=2
octool-cli intel-memory-decode --file analysis/fixtures/r6-z790-refresh-rows.json
octool-cli amd-pm-decode --file analysis/fixtures/r6-x870e-context-model.json
octool-cli amd-core-status-decode --file analysis/fixtures/granite-hob-pm-target1.hob --pm-file analysis/fixtures/granite-hob-pm-target1.pm --pm-version 0x620105 --pm-target-row 8
```

### 用原件重跑第六轮

| 平台 | Track A 回放器 | Track B 回放器 |
|---|---|---|
| WRX90E | [8051 银行、启动和计时器](../analysis/tools/replay-r6-wrx90-a.py) · [独立 Ghidra 解码](../analysis/tools/check-r6-wrx90-sleigh.py) | [Windows 两次 FCH 读取](../analysis/tools/replay-r6-wrx90-b.py) |
| W790 | [两版独立窗口](../analysis/tools/replay-r6-w790-a.py) | [两版 MC_VCCD 电压步进](../analysis/tools/replay-r6-w790-b.py) |
| W890 | [B0/A4 与 AC 刷新](../analysis/tools/replay-r6-w890-a.py) | [四枚按钮与读回](../analysis/tools/replay-r6-w890-b.py) |
| TRX50 | [两个窗口与独立页状态](../analysis/tools/replay-r6-trx50-a.py) | [备用窗口第二枚按钮](../analysis/tools/replay-r6-trx50-b.py) |
| Z790 | [六个 MMIO 字段与邮箱清单](../analysis/tools/replay-r6-z790-a.py) | [OCMB 两个索引和报告](../analysis/tools/replay-r6-z790-b.py) |
| X870E | [SMU 保存目录与 MP5 模型](../analysis/tools/replay-r6-x870e-a.py) | [三个公共字与文件前缀](../analysis/tools/replay-r6-x870e-b.py) |

以下命令分别需要 WRX90E 1405 的原始 CAP 和 OCTool 1.5.06 的原应用。R6 归档另给出各原件的 SHA-256、地址空间和回放的输入范围。[共享应用指令证据](validation/r6-shared-rea.json) · [1405 双视图解码](validation/r6-wrx90-sleigh.json)

```sh
python3 analysis/tools/replay-r6-wrx90-a.py --cap "$WRX90E_1405_CAP" --check docs/validation/r6-wrx90-a-rea.json
python3 analysis/tools/replay-r6-w890-b.py "$ORIGINAL_ELF" --pe "$ORIGINAL_WINDOWS_TOOL" --check docs/validation/r6-w890-b-rea.json
```

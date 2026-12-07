# 原版主板面板的离线回放

在 **Memory / Motherboard → Original board panel → Open board capture…** 打开 JSON，或给 `octool-cli board-panel-decode --file` 传入同一文件。两个入口调用同一个核心解码器。每行保留原 Qt 控件名、字段名、原始输入、显示文本和原窗口可见性。CLI 的 `data.hardware_accessed` 为 `false`。导入失败会清除上一个文件的字段。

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
python -c "from pathlib import Path; import zlib; p=Path('.tmp-codex/tmp'); p.mkdir(parents=True, exist_ok=True); b=Path('analysis/fixtures/granite-shaper-feature-mask-fresh.qz').read_bytes(); (p/'shaper-save.bin').write_bytes(zlib.decompress(b[4:]))"
octool-cli amd-curve-shaper-preview --save-area .tmp-codex/tmp/shaper-save.bin
```

## 复验

原版 Linux x86-64 ELF 的 SHA-256 为 `44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10`。脚本静态读取原字节，在 Unicorn 中执行处理函数，EC、MSR、PCI、Qt 和固件交互按各报告列出的边界模拟。每份报告记录对应模块、地址、范围和反例。常用环境为 Python 3.10 以上、Unicorn 2.1.4 与 Capstone 5.0.7。

```sh
python analysis/tools/replay-board-w790.py --elf "$ORIGINAL_ELF"
python analysis/tools/replay-board-w890.py "$ORIGINAL_ELF" --check docs/validation/six-w890.json
python analysis/tools/replay-board-wrx90e.py --elf "$ORIGINAL_ELF"
python analysis/tools/replay-board-trx50.py "$ORIGINAL_ELF"
python analysis/tools/replay-board-z790.py "$ORIGINAL_ELF"
python analysis/tools/replay-board-boundaries.py --binary "$ORIGINAL_ELF"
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
python - <<'PY'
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
python analysis/tools/replay-board-w790-loadline.py --elf "$ORIGINAL_ELF" --windows "$ORIGINAL_WINDOWS_PE" --output .tmp-codex/tmp/w790.json
python analysis/tools/replay-board-w890-dual.py "$ORIGINAL_ELF" --check docs/validation/w890-dual-refresh.json
python analysis/tools/replay-board-w890-dual-ec.py "$ORIGINAL_ELF" --check docs/validation/w890-dual-ec.json
python analysis/tools/replay-tr5-first-apply-fields.py --elf "$ORIGINAL_ELF" --verify-qt-bmp --output .tmp-codex/tmp/tr5-fields.json
python analysis/tools/replay-tr5-first-enable.py --elf "$ORIGINAL_ELF" --output .tmp-codex/tmp/tr5-enable.json
python analysis/tools/replay-board-z790-tppd.py "$ORIGINAL_ELF" --check docs/validation/six-z790-tppd.json --output .tmp-codex/tmp/z790.json
python analysis/tools/check-z790-tppd-cli.py "$OCTOOL_CLI" .tmp-codex/tmp/z790.json --scratch .tmp-codex/tmp
python analysis/tools/firmware-granite-shaper-capture-pair.py --dxe "$GRANITE_DXE" --smu "$GRANITE_SMU" --study "$SMU_STUDY" --output .tmp-codex/tmp/pairs.json --examples .tmp-codex/tmp/pairs
```

本轮程序来自 `729b7c8`。Windows 共享核心和原指令报告、Linux GUI 与 CLI 的构建输入、文件校验和、回归输出分别收录在[本机复验记录](validation/r2-platform-local.json)和[集成验证记录](validation/r2-platform-integration.json)。六个平台的真机验收均待进行。

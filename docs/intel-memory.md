# Intel 内存控制器时序读取

GUI 的 Intel Controls → Memory timings 与 CLI 的 `intel-memory-read` 共用核心。
当前限定 Raptor Lake-S：CPUID family 6 / model B7、无 hypervisor 标志，并且
`0000:00:00.0` 为 `8086:A700`、PCI class `060000`。不把本页推广为全部 Intel 型号支持。

当前共 83 个字段，其中原有 30 项为 CL、CWL、RCD、RP、RAS、WRPRE、RDPRE、PPD、FAW、RRD SG/DG、
REFSBRD、RFC、REFI，以及 RDRD/RDWR/WRRD/WRWR 各四种目标关系。
SG/DG 表示同/不同 bank group，DR/DD 表示同 DIMM 的不同 rank / 不同 DIMM。
DDR5 不使用 PPD，DDR4 不使用 REFSBRD，对应值为空并明确显示不适用。
WRPRE 是写命令到预充电的间隔，不能当作单独的 WR；不推算未确认的 WR/RTP/WTR。

v2 新增的 13 项是 Rank 0–3 的 RTL，以及 PRPDEN、CSL、CSH、WRPDEN、RDPDEN、XPDLL、XP、
CKE、CPDED。RTL 只对 rank 占用掩码中的有效 rank 显示，空 rank 显示 `Rank absent`；
XPDLL 和 CPDED 限 DDR4，CPDED 允许零。详细位域和单位见[扩展时序说明](intel-memory-extended.md)。

v3 再增加刷新策略、自刷新延迟与 ZQ 校准的 14 个字段，按 DDR4/DDR5 区分别名。
详细位域、零编码和单位边界见[刷新参数说明](intel-memory-refresh.md)。

v4 增加 DDRIO 低功耗指示配置与延迟的 11 个字段，见[DDRIO 说明](intel-memory-ddrio.md)。
配置标志不表示当前硬件处于某个功耗状态；idle_length 无明确单位，保留 encoded。

v5 增加 8 个按目标 Rank 区分的 ODT 引脚掩码，以及 3 个写数据延迟配置，见
[ODT 与写延迟说明](intel-memory-odt.md)。不推断矩阵是否启用、电阻值、有效 tCWL 或 IOL。

v6 增加四个已占用 DDR4 Rank 的 MPR 温度等级和刷新要求，见[温度等级说明](intel-memory-temperature.md)。
这些是控制器存储类别，新鲜度未核实，不代表实时摄氏度或当前刷新率。

## 使用

```sh
sudo octool-cli intel-memory-read --cpu 0 --controller 0 --channel 0 > memory.json
octool-cli intel-memory-decode --file memory.json
```

`--cpu` 是当前进程允许使用的逻辑 CPU，示例中的 0 需按机器情况选择。
controller 为 0 或 1；DDR4 每个 controller 仅 channel 0，DDR5 可选 0 或 1。
空通道的 rank 占用可能保持复位值 0Fh，因此额外要求 D80C/D810 的 DIMM L 或 S 容量非零。
这些是控制器寄存器索引，不直接映射为主板上的 A1/B2 槽位。
GUI 点击 Read once 才读取；可打开 CLI 报告、复制或保存快照。
GUI 保存的 JSON 可由 CLI 离线解码，离线操作不创建硬件后端。

22 个固定寄存器包括内存类型、DIMM 容量非空检查、rank 占用、调度配置及上述时序。
类型与通道不匹配、rank 空缺、未初始化值、未知布局、无访问权限或读取失败均不发布旧时序。
硬件读取比较两组完整寄存器，并检查其间的主桥身份与 MCHBAR；变化返回错误，不自动重试。
这能发现采样期间的变化，但不能保证硬件原子快照或证明训练稳定性。

## 单位和快照

按字段显示手册定义的程序化值：大部分为 `tCK`，RTL 为 `QCLK`，CSL/CSH 为 `MC_DCLK`。
任一 Gear 参数除法覆盖标志开启时，tCK 字段显示 `encoded` 原编码；QCLK 和 MC_DCLK 保持
各自的控制器单位。tZQCAL 的 2*tCK 及 DDRIO 的 8*tCK 也受覆盖标志限制；
DCLK、1024_DCLK、计数和 flag 保持其含义。未明确单位的自刷新延迟显示 encoded。保留 Gear2、Gear4、两项覆盖标志、command-stretch 与 N:1 编码。
不盲目乘 2/4，不从 command-stretch 单字段推断实际总线命令率，不输出猜测的 MHz 或 ns。

新读取的格式为 `octool-intel-memory-v6`，布局键为 `raptor-lake-s-743846-001`。
GUI 和 CLI 仍接受并导出旧版 v1：12 寄存器、30 字段，v2：14 寄存器、43 字段，v3：18 寄存器、57 字段，v4：19 寄存器、68 字段，以及 v5：21 寄存器、79 字段。
打开旧快照不会伪造新增字段，也不自动访问硬件补读；保存时保留其版本。
所有原始寄存器使用 16 位十六进制字符串，防止经过 JSON/Qt 时丢失高于 2^53 的精度。
offset 统一保存为 MC0/channel0 的规范偏移：共享的 D800 不加 channel 偏移，D80C 的 channel 1 是 D810（+4），时序区则为 +0800h。
导入时根据原始字重新计算字段，不信任外部提供的解码数值、内存类型和来源声明。
最多 64 KiB，拒绝缺项/重复寄存器、未知偏移、错误位宽、无效 UTF-8 和过深 JSON。
一次快照必须包含所声明版本的全部寄存器（v1 为 12，v2 为 14，v3 为 18，v4 为 19，v5 为 21，v6 为 22）；版本与寄存器集合
不匹配时拒绝导入，不将不完整采样补零成成功结果。

## Z790 原版 ADL 面板的离线时序回放

在 **Intel Controls → Memory timings → Open snapshot** 打开模拟夹具，或执行 `octool-cli intel-memory-decode --file analysis/fixtures/z790-adl-timings-simulated.json`。该夹具选择 MC0 CH1，原页面行号为 0，邮箱目标号为 3。`CMD Rate` 的原编码 2 显示为 3，`tRPab_ext` 的原编码 18 显示为 18。两个字段保留原版名称和显示值，物理单位待确认。[模拟夹具](../analysis/fixtures/z790-adl-timings-simulated.json)

`octool-intel-adl-timings-v1` 使用四份 64 位 RTL 原字，依次对应 MC0 CH0、MC0 CH1、MC1 CH0、MC1 CH1。某通道的八个字节中只要有一项同时异于 `0x19`、`0xff`，原控件就把它加入列表，零也是有效字节。`selected_row` 是该列表的零起始行号，保留的槽位依次对应邮箱目标 1、3、2、4。本期离线输入限定 `cpu=intel-06_b7`、`host_bridge=8086:a700`。原 `isit_adl` 还识别其他 Intel PCI 设备，此处的平台标记由输入方提供。

每条 `transactions` 记录包含原 64 位 MSR 请求及按读取先后排列的 `reads` 原字。索引 `0x17` 的低 DWORD 位 4:3 加 1 得到 `CMD Rate`，索引 `0x06` 的位 12:8 直接显示为 `tRPab_ext`。这两项由模拟邮箱应答提供，与 MCHBAR 快照分别解码。

GUI 的 **Trace status** 和 CLI 的 `confirmed` 标出已取得完成码 0 的模拟读取。原程序首次读取后最多再轮询 100 次，达到上限仍忙、或完成码非零时，也会把最后一个低 DWORD 送进显示函数。在这两种情况下，输出保留 `display`、`last_reply` 和相应错误。对于提前中断但已有应答的记录，`original_display_reached=false` 表示 `display` 仅由最后捕获的原字计算。没有应答时 `encoded` 与 `display` 为 `null`。`read_error=true` 表示最后一次模拟读取失败。该入口全程在文件中回放，真机验收待进行。[原程序指令与回放结果](validation/six-z790.json)

### 比较两个原窗口的 tPPD

在同一 **Open snapshot** 入口打开 `z790-tppd-sources-simulated.json`，或运行 `octool-cli intel-memory-decode --file analysis/fixtures/z790-tppd-sources-simulated.json`。GUI 中的两行 `tPPD` 分别显示 7 和 11。**Original source** 列给出各自的原函数，**Raw word (hex)** 列保留应答或 MMIO 原字，CLI 的 `fields` 给出相同数据。[双窗口模拟夹具](../analysis/fixtures/z790-tppd-sources-simulated.json)

| 原版窗口与函数 | 目标如何选取 | 示例中的原始证据与显示 |
| --- | --- | --- |
| `adl_timings` 的 `intel_adl_memtime::timings_adl3` | 在可见列表里选择 MC0 CH1，邮箱目标 3。连续两行都提交 `0x8003061e00000000`，分别取得应答。 | `tRPab_ext` 首次取得 `0x00401a00`，显示 26。标记 `field="tPPD"` 的第二笔取得 `0x00701b00`，位 23:20 显示 7。 |
| `intel_memtime::timings_adl` | 检查 MC0 CH0 和 CH1 的 16 个 RTL 字节。任一字节同时异于 `0xff` 和 `0x19`，选 `0xe000`，否则选 `0x1e000`。 | 原窗口始终读取所选控制器的通道 0。示例在 `0xe000` 读到 `0x00b00000`，位 23:20 显示 11。即使四个槽位全部缺失，本窗口仍选 `0x1e000`。 |

`octool-intel-adl-timings-v2` 允许为相同请求分别提供 `field="tRPab_ext"` 和 `field="tPPD"` 交易。省略某行交易会保留该行的缺失状态。省略 `tppd_mmio` 时仍显示已捕获的邮箱值，省略邮箱交易时仍显示有来源的 MMIO 值。`tppd_comparison` 为 `same` 或 `different` 时表示两次已确认的模拟读数相同或不同。缺少一侧为 `missing`，有两份数值但读取未确认时为 `unconfirmed`。非 kmod 的原 `Read_MMIO` 映射失败会返回零，`mapping_failed=true` 因此产生 `display=0`、`raw=null` 和 `confirmed=false`。对于只知道读取失败的记载，`read_error=true` 保留未知的显示值。

两笔索引 `0x06` 的交易都提供时，原循环必须先退出 `tRPab_ext` 的轮询，才能提交 `tPPD` 请求。若所给第一笔仍不完整，`previous_row_incomplete=true` 标出这项矛盾，第二笔保留给定的原字与计算值，`original_display_reached=false`。这时仍可独立查看 MMIO 读数。单独提供标记为 `tPPD` 的后续交易，也可以查看该项观测。

两个原窗口都直接输出位域，没有 DDR 类型判断。现有 Raptor Lake-S 寄存器快照按 Intel 规格将 `tPPD` 限定为 DDR4。双窗口回放保留原显示，来源、目标和采样时刻分别以各自的记录为准。物理单位及真机效果仍待验收。[原指令重放与模拟边界](validation/six-z790-tppd.json)

### kmod 完成记录与零值

在 **Intel Controls → Memory timings → Open snapshot** 打开 `z790-kmod-tppd-simulated.json`，或运行 `octool-cli intel-memory-decode --file analysis/fixtures/z790-kmod-tppd-simulated.json`。样本记录了一次请求层错误。随后完整的 64 位完成值达到 1，且本次模拟明确给出 `0x1234567800b00000`。原访问器取低 32 位 `0x00b00000`，窗口显示 `tPPD=11`。GUI 同时显示请求错误，CLI 报告 `completion_reached=true` 和 `confirmed=false`。独立邮箱窗口仍显示 7。[模拟输入](../analysis/fixtures/z790-kmod-tppd-simulated.json)

`tppd_mmio.kmod_result` 适用于 `octool-intel-adl-timings-v2`。`completion_reads` 按顺序提供完整的 64 位状态，本次读取在首个 1 处退出。`samples_consumed` 给出本次实际采用的项数，`last_completion` 保留其中最后一项。`returned_word` 只填写本次模拟读取明确提供的 64 位结果，缺失或 `null` 都表示未知。可选 `request_status` 取 `ok` 或 `error`，单独记录请求诊断。`raw` 和 `accessor_return` 表示从已完成且有明确返回字的记录取得的低 DWORD。

| 离线观察 | 窗口和 CLI 的呈现 |
| --- | --- |
| 观察期间只有 `0x0000000100000001`、2 或其他非 1 的值 | 等待尚未结束，`display=null`。 |
| 状态恰为 1，未记录本次返回字 | `completion_reached=true`，数值未知，`display=null`。 |
| 状态恰为 1，本次明确返回零，请求成功 | 显示 0，`confirmed=true`。 |
| 另一个原分支明确记录非 kmod 映射失败 | 原访问器返回 0，`raw=null`、`display=0`、`confirmed=false`。 |

回放文件和包含显示字段的导出文件均沿用 64 KiB 快照上限。取值和完成判断已通过原指令回放验证，真机读取效果待验收。[kmod 回放证据](validation/r3-z790-kmod-tppd.json)

## 依据和边界

依据 Intel 官方 [743846-001 桌面版手册](https://cdrdv2-public.intel.com/743846/743846-001.pdf)，
2022 年 10 月 Rev.001，标题明确为 Raptor Lake-S。已下载完整 PDF 并核对相关表格；
文件 SHA256 和对应章节见[来源记录](validation/intel-memory-sources.json)。
PCI ID 另核对 Linux v6.12 的
[`uncore_snb.c`](https://github.com/torvalds/linux/blob/v6.12/arch/x86/events/intel/uncore_snb.c)。
没有把移动版 764981 的页面当作本平台依据，也没有复制第三方程序的实现。

MCHBAR 只读 PCI 48h/4Ch，要求已经启用、基址非零且保留位符合定义。程序不会开启或重定位
该窗口。MC1 偏移 +10000h，时序区 channel 1 偏移 +0800h；不访问广播区域，不搜索未知地址。
所有硬件请求均为读取，沿用现有 Linux 后端，不修改 `.ko`、HAL 或 ABI。

本轮提供限定平台的时序读数与快照功能；没有恢复训练命令或时序写入。
其它 Intel 型号的 RTL、IOL、频率/特殊 Gear 换算、板级 PMIC/VRM/EC/时钟和真正的训练控制仍有缺口。
自动化覆盖合成设备、故障位置、采样变化、离线输入和 GUI 生命周期；目标真机尚未验证。

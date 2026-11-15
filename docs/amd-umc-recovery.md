# AMD UMC 字段消费者与剩余调参问题（2026-10-10）

<!-- umc-recovery-728671d -->
后续已完成 UMC 生产读取和离线快照，见[实现与验证](amd-umc-implementation.md)。
下面的“尚未执行构造 / 尚未接入”是历史阶段记录；后续构造已验证 19 组，PBO 静态研究仍保留。

以下保留此前记录；本次新增功能与验证以以上链接为准。

本轮继续执行固定原 ELF 中的代码，所有硬件返回均由模拟器提供。
这份研究补足字段来源，不作为 AMD/Intel 真机内存时序已恢复的结论。
已接入生产程序的功能另见[平台恢复增量](platform-controls.md)。

## UMC 字段与分组

新增[原指令执行工具](../analysis/tools/legacy-amd-umc.py)、
[固定原字节 fixture](../analysis/fixtures/legacy-amd-umc.json)和
[完整结果](validation/legacy-amd-umc-analysis.json)。
原 ELF SHA-256 为 `44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10`，
fixture SHA-256 为 `0a4cfbda11940d92d8cc24bdde0bf48350631881359f4ae2572cb131de834be9`（UTF-8/LF）。

- 执行 `AMD_UMC::AMD_UMC` 的常量构造前缀，止于 `0x262a7e` 的平台查找之前，55,217 条原指令。
  底层 `RW_MMIO_AMD` 构造为明确替身，没有执行它的探测或写入。
- 提取 212 条 `[寄存器相对偏移, 最低位, 最高位]`、212 个标签与 12 组展示标签，
  其中有 206 个唯一标签、56 个唯一寄存器偏移。
- 完整执行 `Read_Value`（`0x234360`）和 `Populate_Values`（`0x28e2f0`）。
  每组输入执行 249,193 条原指令，56 次 E0 索引写与 E4 数据读；4,000 微秒延迟被模拟，未等待或访问真实硬件。
- 全零、全一、`0x12345678`、按偏移变化、同名字段冲突五组输入均逐项核对 212 个字段和全部 12 组结果。
  字段先右移，再按包含两端的位宽掩码；分组阶段没有进行 MHz、周期或物理单位换算。

原始字段保留在[机器可读契约](../analysis/contracts/amd-umc-fields.json)；
必须以唯一 `index` 加偏移/位域定位，不使用标签作为唯一键。

## 已证实的同名字段问题

原 `Populate_Values` 分组通过字符串查找，遇到首个同名标签后停止。
因此后面的同名字段不会被相应分组选中。原指令执行重现了该行为；专门的冲突向量令第一处为零、后一处为非零。

| 标签 | 第一处偏移 | 后一处偏移 |
|---|---|---|
| Cmd2t | 0x200 | 0x120c |
| Tcl | 0x204 | 0x1210 |
| Tcwl | 0x214 | 0x1210 |
| Tmod | 0x234 | 0x1208 |
| Tmrd | 0x234 | 0x1208 |
| Txs | 0x238 | 0x1204 |

例如按偏移生成的测试数据令两处 Tcl 分别为 4 与 34，原分组仍选择 4。
这是消费者的可复现行为；尚不能断言后一组属于哪种 DDR/通道模式，也不能直接把它改成某台机器的运行时序。

原构造的后半段还包含平台标志、BDF 回退与多级地址搜索，并可能在 Shimada/TR5 路径跳过地址区段。
此工具没有执行这些路径；单纯枚举 `base + channel*stride` 不足以证明实际通道选择正确。
下一步需贯通这些选择条件及 `amd_umc` 界面刷新中的转换，之后再接入生产读取。

复现（依赖与既有 NVL 模拟器相同）：

```sh
PYTHONPATH=build/reference-tools python3 analysis/tools/legacy-amd-umc.py \
  --output build/amd-umc-recheck.json
```

本次 UMC 工具依赖本机已有、尚未全部同步到云端分支的 NVL 研究文件。
这些文件保留在用户的原工作副本；不将本地五组实验计入云端平台核心的 26 个场景组。

## AMD PBO 不能直接照抄的路径

[新增静态证据](validation/legacy-amd-pbo-followup.json)记录完整原指令和函数哈希：
`AMD_PBO` 构造（`0x239150`）、`set_curve_opt`（`0x239400`）、`set_fmax`（`0x2397b0`）。

- Curve Optimizer 路径连续使用多个消息编号与重复参数写入；仅提取一个 A3 命令编号不足以恢复完整语义。
- Shimada PBO 的消息/响应/参数地址与本轮恢复的 BIOS SMUIO 地址不同，不能混用同一个 mailbox profile。
- FMax 路径使用固定 BDF 0 的 B8/BC 间接通道，并先写 `0x50200 = 1`；当前函数体内未观察到对应恢复。
  后续还按标志选择 `0x70` 或 `0x6d`。不能把这一整段等同于单个频率参数提交。

以上是暂未启用 PBO 高层设置的具体原因；保留研究入口，而不是以无条件 Applied 掩盖返回状态。

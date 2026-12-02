# 9950X3D 固件还原记录

本轮参考 ASUS ProArt X870E-CREATOR WIFI BIOS 2503 和 SMU/MP5 98.84.0。REA 6.7.0 与 Ghidra 12.1.4 的[参考输入分析](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/46902151527)生成了十个 UEFI 模块的结果和 SMU/MP5 指令清单。测试使用参考固件及合成输入。目标机器当前 BIOS 与实测结果仍缺采集。

## Curve Shaper 配置预览

GUI 的 **Open Shaper configuration** 和 CLI 的 `amd-curve-shaper-preview --file config.bin` 共用解析器。用户提供 1428 字节参考配置块，即 SMU `0x134c4` 对应的数据。每档三点分别显示基线、原始保存值、`−50..30` 限幅后的值及最终发送计数。相加溢出有符号字节时，界面和 JSON 会标明回绕。例如文件基线 127 与保存值 31 产生限幅后的 30 和最终发送值 −99。

新实验通过 150 个配置样例及 1 个缓冲区不可用样例。它执行原始配置处理器 `0x1f9a4`、描述符构建器 `0x3b418` 和打包循环 `0x2ab74`。缓冲区映射、DMA、完成与发送为合成服务。配置块无来源标记，程序接受的离线文件仅用于预览。当前基线、提交后的实际硬件效果和真机验收仍缺采集。复现脚本及示例导出见[配置预览说明](amd-granite-curve-shaper.md#offline-configuration-preview)。

## APOB 描述符和核心映射

在原 IA32 生产器 `0x118a` 中，`0x4552` 接收选择器 `0x61`、通配子类型 `0xff`。新回放覆盖目录回退分支及内部 `0x70` 探测失败后从 24 字节目录条目返回的路径。选择第一个低字节匹配的条目，随后检查 APOB 签名和大小。真实 PEI 分配器发布独立 GUID `30b174f3-7712-4cca-bd13-d0b8a8801997`，描述符给出容器大小和地址。96 组用例含 18 次发布，其余输入在所检边界内未发布。目录获取、前置条件和发布后的保留内存步骤仍有实验边界。

该描述符连接到已有的 APOB 输入路径。核心状态 HOB、SMU 低十六位掩码与 OS 核心仍缺字段级绑定。复现脚本见[目录及描述符回放](../analysis/tools/firmware-granite-apob-descriptor.py)。

## 供电轨寄存器回传

1,152 对合成操作串联初始 RSMU 表中的 `90h` 和 `91h` 包装函数、原始 SVI 寄存器函数及参数槽写回。读路径把响应位 15:8 写入参数槽，写路径保留参数槽并只在完成路径报告状态 1。960 对样例中返回字节与写入数据不同，表明读路径取自独立响应输入。模拟控制器回复、锁及状态字之后的处理留在实验边界。真实寄存器语义、物理供电轨绑定和独立设置回读仍待验证。复现脚本见[寄存器响应回放](../analysis/tools/firmware-granite-rail-response.py)。

## 功耗模型字段

2,304 组回放从本地端口位 5:2 开始。代码 0 或 1 更新选择字节，其余代码沿用旧值。索引后的两项原样复制到 `0xa6fc` 和 `0xa704`，再进入汇总。两项都进入 `0xa388`、`0xa38c`，仅第二项还进入 `0xa390`。表、寄存器输入和所选倒数为合成值。核心 0/4/12、CCD 0/1/2/6/8 和公共配置 259/260/261/262/269 的物理单位仍未确认。复现脚本见[加项来源回放](../analysis/tools/firmware-granite-addend-routing.py)。

## 云端验证

应用验证提交 `34022ac`，研究验证提交 `2f0a327`。应用与研究提交之间的变更仅涉及研究脚本、REA 工作流和文档。最终发布提交收录验证结果。

| 验证 | 通过 |
| --- | --- |
| [跨平台核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/46904125412) | 4/4 |
| [无 GUI 的 CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/46904136823) | 13/13 |
| [Linux GUI、安装和内核](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/46904149641) | 26/26 |
| [REA 固件研究](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/46906231055) | 1/1 |

共 44 项。11 个 Linux 目标包含 EL7，CLI 各通过 45 个 CTest 与 1,745 条 JSON 测试。REA 重新执行十个 UEFI 模块的分析及 50 项回放。四项新增结果和本机相符，46 项既有结果与本轮重建的参考运行相符。详见[验证清单](validation/amd-granite-dec2-ci-34022ac.json)。

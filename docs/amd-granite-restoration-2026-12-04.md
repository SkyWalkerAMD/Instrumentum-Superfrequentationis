# 9950X3D 固件还原记录（12 月 4 日）

参考输入为 ASUS ProArt X870E-CREATOR WIFI BIOS 2503、SMU/MP5 98.84.0。REA 6.7.0 与 Ghidra 12.1.4 生成指令及反编译记录。回放核对原固件字节，使用合成的寄存器返回、内存数据和回调。当前未对 9950X3D 真机执行验证。

## Curve Shaper

GUI 与 CLI 都能将离线配置和 MP5 接收表逐点比较。第一个文件为 1428 字节的 SMU 配置。第二个文件是 60 字节的 MP5 接收表，其中 15 个小端 binary32 值分别编码有符号字节计数。同一解析器校验两个文件，并输出每个点的发送计数、接收计数及是否吻合。离线读取无需初始化硬件后端。

```sh
octool-cli amd-curve-shaper-preview --file config.bin --mp5-file receiver.bin
```

SMU 原指令把本地 `0x134c4` 起始的 1428 字节经描述符保存至槽位 5；恢复由同一槽位把完整配置拷回原地址。16 组保存及恢复覆盖已有槽和首写分配，并重复核对目录、边界和指针更新。另覆盖缺失槽位，并在原固件循环处由预算终止。DMA、完成信号和恢复后的处理由测试模拟。

96 组消息前缀回放中，有 16 组恰好收到五个数据包。此时 15 个存储值已全部吻合，提交包尚未处理。提交分支会请求重建两类模型，实验用回调标记这些调用。当前基线读取、模型更新和实际硬件效果仍需验证。复现见 [Curve Shaper 说明](amd-granite-curve-shaper.md)及[原指令回放](../analysis/tools/firmware-granite-shaper-receiver.py)。

## PM 槽位与核心映射

执行原 SMU 初始化尾段后，活动目标各更新两个寄存器的低两位，核心列表和命令重映射保持原值。1,386 例包含 484 组尾段回放、392 组与初始化前半段串联的回放和 510 组 APOB 路径对照。参考 Provider A 使用不同的寄存器坐标，对照还发现四个候选组编号共用两个地址。该地址路径不足以绑定 PM 槽、物理 CCD 和 OS 核心。见[初始化尾段证据](amd-granite-initializer-tail.md)。

## 功耗表字段单位

MP5 `0x2d59c` 用每次采样的计时差和已追到 GHz 标度的频率模型生成参考计数，再与 CCD 第 6 行使用的计数差比较。324 组双采样和 7 组禁用条件覆盖截断、回绕和门控。计时器实际频率与被计数的硬件事件仍缺独立定义，因此核心第 0/4/12 行及 CCD 第 0/1/2/6/8 行继续显示原始单位。见[计数源与模型对照](amd-granite-counter-reference.md)。

## 第二路电压轨

按 Richtek RT3674FE 参考手册，在两个 RSMU 邮箱和三个合成通道回放 `90h` 的字节响应，覆盖全部 512 个参考 VID 编码。测试复现高位、低位、高位依次读取时的反例。两次高位一致，甚至两组返回完全相同，分别读取拼出的 VID 仍可能在任何一个读时刻都不存在。该主板实际控制器和供电轨绑定仍需核实，第二路独立写入及回读也仍待验证。见 [VID 回放及边界](amd-granite-svi3-vid.md)和 [Richtek 官方数据手册](https://www.richtek.com/assets/product_file/RT3674FE/RT3674FE_DS-00.pdf)。

## 云端验证

应用提交 `aeb9145`。CLI 矩阵运行在 `cac0f43`，这个提交修正了缺失 MP5 文件用例的测试循环，应用代码相同。研究矩阵使用 `6937ca7`。

| 验证 | 通过 |
| --- | --- |
| [跨平台核心](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/47275992297) | 4/4 |
| [无 GUI 的 CLI](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/47276539592) | 13/13 |
| [Linux GUI、安装和内核](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/47276005655) | 26/26 |
| [REA 固件研究](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/47351660000) | 1/1 |

11 个 Linux 目标包含 EL7，CLI 各通过 45 个 CTest 和 1,755 条 JSON 测试。抽查的 EL7 与 Ubuntu 24.04 GUI 均通过 272 项。REA 重新分析十个 UEFI 模块并执行 54 项固件回放，四项新增报告与本地一致，50 项既有报告与上一轮一致。详见[验证清单](validation/amd-granite-dec4-ci-aeb9145.json)。

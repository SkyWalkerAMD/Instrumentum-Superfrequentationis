# 原NVL配置存取：文件门禁、逐核字段与ratio列表

日期：2026-10-09；原ELF SHA
`44598dc8177050599afcc46f6355504161f942330d7917d1aaa010d864aaff10`。
这是追踪第三个set_ngu_ratio调用者得到的文件导入路径，不是另一个单字段NGU按钮。
原Qt连接证据已经确认Load Profile（Ui+360、objectName=load_profile）连接到
`intel_ctl6::on_pushButton_12_clicked@0x6182d0`，Save Profile连接到`_11@0x615630`。
本页未执行真实对话框、完整配置应用或设备。最初42项实验到第一笔MSR请求；
后续59项执行固定MSR前置序列、146项核对逐核循环/保存片段与VF整数编码；
最新240项推进到四组ratio列表结束，并执行原保存入口到64个ratio字段生成完毕。

## 固定导出长度与只有下限的导入检查

原保存函数在`0x6177ca..0x6177e2`的24字节片段向ostream.write传：
buffer=rbp-1930，length=18f2，即**6386字节**。本片段直接执行到合成write边界，固定宽度已验证。
完整保存函数有11413字节；下文已分段执行其ratio字段生成及逐核保存，其他字段和真实硬件查询仍未完整恢复。

加载函数先用QFile.open(11h)，再通过C++ filebuf独立打开文件，tellg、seek到末尾、tellg、关闭，
以两次位置的差值作为length。原比较`cmp length,18f1; jbe reject`，因此只拒绝<=6385。
之后以另一filebuf重新打开，直接执行`istream.read(rbp-1930,length)`；没有上限夹值或精确6386检查。

| 合成报告的length | 原加载行为 |
|---:|---|
| 6385及以下 | 显示File wrong size，不读配置、不到MSR |
| 6386 | 请求6386字节，继续应用入口 |
| 6387、6392、6393、8192等正值 | 原指令将完整length传read；本实验在该边界停止，不执行超长复制 |

本函数栈canary在rbp-38，与read目标相距18f8=6392字节；6386字节导出区域之后只有6字节间隔。
如果真实read完整交付6393个或更多正长度字节，就会触及canary区域。报告保留原地址/运算，
**没有在宿主或模拟器实施这种越界复制**，也没有生成可用的攻击文件或推断任意代码执行。
原栈保护检查在返回时；仅有该检查不能作为导入长度验证的替代。

tellg失败的返回值同样未单独检查。若合成first=0、last=-1，差值按64位形成ffffffffffffffff，
通过无符号下限判断并传到read。该位型作为C++ streamsize又是-1，本页不推断标准库会执行
超长复制；这是原调用者缺少错误判定的证据。两次tellg均-1时差值0，则走小文件拒绝路径。

## 短读仍进入原MSR命令

报告长度6386时，给原istream.read合成交付0、1、4、6385或6386字节，再让其正常返回。
原槽没有检查gcount、failbit或读后的流状态，close后立刻调用`percoreoverride_en@0x3741c0`。
本轮实际执行该原函数的前缀及原Wrmsr叶函数，直到其libc write边界，记录：

```text
path = /dev/cpu/0/msr
lseek offset = 0x150
write count = 8
bytes = 00 00 00 00 14 00 00 80
```

即使交付0字节，仍到达这一请求。不能把“流read调用返回”当成配置读取成功。
为清晰观察短读，实验预先把局部配置区设置为5a或a5，并使用00/ff两种合成内容；未交付部分
保持受控初始值。这里不是声称真实进程的未初始化栈总为这些值，后续字段如何使用仍另行研究。
任意内容的精确长度文件在首个硬件请求前没有内容签名、版本、字段或校验和验证。

这42项实验的所有open/lseek/write和Qt/C++流均为合成接口，没有打开真实MSR文件。执行停在第一笔write之前，
没有运行该命令、后续忙轮询、bit3更新、其余配置写入或Applied提示。
percoreoverride_en静态后续确有Rdmsr busy循环、额外读取、OR8和80000015写命令，但这42项实验未把这部分
计算为动态通过。不能把第一笔命令写请求误称为已经改变了某个真实硬件配置。

QFile打开失败、第二次filebuf打开失败、过小文件均单独覆盖，走消息/析构后返回，不到MSR。
filebuf.close返回失败则只设置流错误位，仍可能继续；该合成组合也到达首个MSR边界。
Qt取消是空路径和QFile.open=false的明确合成前提，不是本轮真实点击对话框的结果。

## 后续格式恢复入口与本轮范围

新fixture含加载函数6161字节、percoreoverride_en的196字节、24字节保存片段，共6381字节，
复用固定Wrmsr fixture。SHA
`70f812290be3721799ac44f142ee74ac91941096ea5be27d5d3422ba20ce8a9d`。
42项门禁刻画和4项回归已在Windows通过并接入CI；报告保留读请求、流事件、原始缓冲哈希和MSR请求。

静态报告还列出配置栈区的直接RBP相对操作数及调用点，供下一步恢复字段：
例如NGU从rbp-2f9取一字节，即配置偏移1637h（5687），于619093调用set_ngu_ratio；
这条导入路径限定该参数为0..255，与单字段toUInt→signed int的入口不同。
索引数组、别名指针、全字段定义和Save/Load对称性尚未核完，不将这份操作数清单当成完整格式。
后续包含每核MSR、四组ratio列表、时钟发生器、UFS、VF点及OCTVB对象操作；
下文分别扩展逐核及ratio实验，时钟等后续部分仍不在动态范围内。单位、CPU型号及寄存器合法范围不从字段名推断。

```sh
PYTHONPATH="$PWD/build/reference-tools" python3 analysis/tools/legacy-nvl-profile.py \
  --output build/nvl-profile.json
PYTHONPATH="$PWD/build/reference-tools" python3 -m unittest discover \
  -s analysis/tests -p 'test_nvl_profile.py' -v
```

[静态加载/保存/调用证据](validation/legacy-nvl-profile-analysis.json)；
[42项原指令观测](validation/legacy-nvl-profile-windows.json)。生产GUI目前没有此配置导入功能。
将来恢复时需独立定义精确格式、完整读取、字段/平台验证及确认后应用；不在内核协议中补救文件错误。

## 接续：固定MSR前置序列与失败传播

同日新增 [legacy-nvl-prefix.py](../analysis/tools/legacy-nvl-prefix.py)，复用上述原加载函数，
完整执行原 `percoreoverride_en`、`Wrmsr`、`Rdmsr`，另从同一SHA的原ELF提取：

| 原函数 | 地址 | 原代码字节数 |
|---|---:|---:|
| Wr1AD(int × 8) | 0x373b30 | 93 |
| Wr650(int × 8) | 0x373a70 | 93 |
| get_32bit(unsigned char × 4) | 0x4b3090 | 72 |

新增fixture合计258字节，SHA为
`4f3583a200896ad98c7d19d683ee5626d9c1195bfe2a974f5b0f4f3a654fd76c`。
三个helper执行原指令，Qt、C++流和libc接口仍为合成。到 `0x6187a4` 停止，
即两个固定helper之后、读取对象核数并进入逐核应用之前；没有执行宿主设备I/O。

成功应答条件下的请求顺序如下；表内均为原始位型，不能直接解释为硬件单位或推荐设置。

| 顺序 | 请求MSR偏移 | low32 | high32 | 原代码来源 |
|---:|---:|---:|---:|---|
| 1 | 0x150 | 0 | 0x80000014 | percoreoverride_en的初始请求 |
| 2 | 0x150 | 额外一次Rdmsr所得low32 OR 8 | 0x80000015 | 初次busy轮询之后的更新请求 |
| 3 | 0x1ad | 0x23232323 | 0x23232323 | 导入槽把八个参数全部设置为0x23后调用Wr1AD |
| 4 | 0x650 | 0x23232323 | 0x23232323 | 再次设置八个0x23参数后调用Wr650 |

第二笔请求后还有一次busy轮询；只有该循环返回才到两个固定helper。
两个helper通过原get_32bit按小端拼接八个字节，再进入原Wrmsr叶函数。
内存读钩子确认：从合成istream.read返回到本实验终点，原指令没有读取配置缓冲区。
入口 `0x6182e8` 的 `or [rsp],0` 栈页探测发生在文件读取前，独立记录，未误计为配置数据使用。

报告长度仍为6386时，合成交付0、1、6385、6386字节，分别填00/ff；MSR应答low取0、1234、ffffffff，
共24种组合都出现上述四笔请求。固定两个preset与这些配置内容无关，第二笔150的low取决于合成MSR回复。
这是有限场景的原指令观测，不能推断整个导入过程不使用配置或每种硬件都能成功完成。

新增故障组合说明：

- write返回-1或4字节、lseek返回-1、close返回-1时，原代码仍走完四笔写请求。
  lseek失败场景只记录请求的MSR偏移，不能把它当成真实fd已经定位到该寄存器。
- 初始查询或第二笔提交后的busy持续置位，会持续轮询；读取失败、EOF或只返回4/7字节时，
  受控栈中残留的busy高位也会使循环不结束。每次在3000条指令预算停止，未称原程序具有超时出口。
- 初次轮询成功后，原代码再调用一次Rdmsr。这一次返回-1时，没有重新验证结果；
  栈缓冲保留上一次读值，仍OR8并提交。回归用reply_low=42h验证后续low=4ah。
- 文件取消、打开失败或报告长度6385仍走原拒绝返回。6387字节由模拟器在读取边界停止；
  这个停止属于实验保护，不是原程序的上限检查。

59项结果为37项到达前置序列终点、16项按预期耗尽指令预算、5项原函数返回、1项超长读边界停止。
新增5项回归覆盖短读副作用、两段轮询、写/定位/关闭失败、额外读取失败和前置文件门禁。
Windows本地全部符合预期；已接入portability workflow及artifact列表，本批修改尚未运行新云端CI。
完整观测见 [59项原指令报告](validation/legacy-nvl-prefix-windows.json)。

```sh
PYTHONPATH="$PWD/build/reference-tools" python3 analysis/tools/legacy-nvl-prefix.py \
  --output build/nvl-prefix.json
PYTHONPATH="$PWD/build/reference-tools" python3 -m unittest discover \
  -s analysis/tests -p 'test_nvl_prefix.py' -v
```

上述59项的终点为 `0x6187a4`；下面的新实验继续核对其后的逐核字段、保存对应关系和失败出口。
旧ELF没有修改，新GUI尚未提供Profile导入；研究覆盖推进不表示原导入缺陷已修复。

## 接续：逐核字段、CPU路由与VF往返反例

同日新增 [legacy-nvl-cores.py](../analysis/tools/legacy-nvl-cores.py) 和
[8项关键回归](../analysis/tests/test_nvl_cores.py)。原加载函数仍从入口执行，经过前述文件读取及固定序列，
到 `0x618aa5` 停止，即逐核循环之后、构造后续ratio列表之前。
保存端只执行明确准备栈帧的 `0x6169ea..0x616dd6` 片段，合成 `Rd_PC_Ratio` 和
`check_vfpt_percore_nvl` 的返回值；没有执行完整Save槽、这两个查询函数或真实文件保存。

新增fixture合计1857个原代码字节，SHA为
`be1bb6aeba8051be1a746c3fadbefa89f3f0a83f8be78b9d731d778b4d08726e`：

| 原代码 | 地址 | 字节数 |
|---|---:|---:|
| get_Processor_Mask | 0x4b1550 | 52 |
| WrmsrTx | 0x36f670 | 168 |
| RdmsrTx | 0x36f880 | 172 |
| Wr_VFPoint_offset_percore_nvl | 0x38ab30 | 399 |
| 保存逐核片段 | 0x6169ea | 1004 |
| 保存零核分支、范围错误分支 | 0x617e32、0x617e60 | 12、50 |

复用原Load/固定序列/MSR叶函数fixture，所有依赖均检查SHA。拓扑对象和非空GLOBAL_NVL_MEM_CFG为合成；
本轮没有恢复构造器如何产生这些数组，也未执行VF helper中单例为空时的构造分支。
解释器只执行已提取的原指令，拒绝系统调用/硬件指令；文件、Qt、libc设备接口仍由模型提供。

### 部分文件布局与保存/加载对应

下表偏移相对6386字节配置缓冲，`i`为零起始核心序号，`j`为零起始VF数据序号。
相邻偏移及每核30字节步进支持128行、每行15个两字节值的布局推导；没有找回原C结构声明。

| 文件偏移 | 原存储/读取宽度 | 保存来源 | 逐核加载用途 |
|---:|---|---|---|
| 0x0026+i | 无符号8位 | Rd_PC_Ratio返回值的低8位 | 命令0x11的low32，零扩展 |
| 0x00a6+4i | 32位 | 命令0x10应答low32 | 正常行范围内，本段不读取；不能机械地把它当成0x11完整写回值 |
| 0x02a6+4i | 32位 | 命令0x26应答low32 | 命令0x27的原始low32 |
| 0x04a6+4i | 32位 | 命令0x210应答low32 | 命令0x211的原始low32 |
| 0x06a6+30i+2j | 保存低16位；加载有符号16位 | VF查询向量每行第二个int的低16位 | 调用VF helper时符号扩展到32位 |
| 0x15a6+i | 无符号8位 | VF查询向量行数的低8位 | VF循环次数，原加载未夹到15 |
| 0x168c | 无符号16位存储 | 控制对象+0x19c核数的低16位 | 本段不读取；加载循环使用当前控制对象核数 |

这张表只解释位宽、位置和原调用来源，不给电压/频率单位或可写范围。特别是文件中的16位值，
不能因函数名包含offset就直接当作毫伏提供给新GUI。

加载次序是每核依次发0x11、0x211、0x27，各自之后检查MSR应答high32的符号位，
随后循环发送该核的VF点。三个普通命令的high32计算为：

```text
0x80000000 | ((core_id[i] & 0x1fff) << 13) | command
```

样本 `core_id=0x2001` 被截为1；读取掩码与字段移位均由原指令执行。
当前核数为0或负数会跳过逐核段，但前面四笔固定写请求已经执行。
当前核数为129、两份拓扑数组也有129项时，原循环不会拒绝第129行：
该行的byte/0x211/0x27分别读到文件0x00a6、0x06a6、0x04a6，已经进入其他字段。
这是合成拓扑下的越行证据，不表示某个实际NVL平台确实会提供129个这样的条目。

### CPU编号与命令内核心标识是两条独立路径

`get_Processor_Mask` 在本函数体内实际做带范围检查的32位向量取值：
对象+0x80/+0x88为begin/end；返回值直接传给WrmsrTx/RdmsrTx的第四个参数。
这两个叶函数取参数低32位，以原格式 `/dev/cpu/%d/msr` 构造路径，未进行位掩码展开。
GLOBAL_NVL_MEM_CFG对象+0xdd8/+0xde0的另一份向量决定上述command里的core_id。

合成映射 `core_ids=[0x2001,0x123]`、`cpu_indices=[7,11]` 的原指令观测：

- 第一核三笔普通命令请求 `/dev/cpu/7/msr`；第二核请求 `/dev/cpu/11/msr`。
- VF helper调用普通Wrmsr/Rdmsr，路径固定CPU0；核心标识和VF点号放在命令high32中。
- cpu_indices为ffffffffh或80000000h时，合成sprintf产生负数路径。实验仍合成open结果，
  没有证明真实系统存在这些路径或能执行它们。

因此不能把函数名中的Mask解释成CPU亲和性位集，也不能把VF的CPU0路径单独判为目标错误；
真实硬件如何解释命令内标识仍需规范或硬件证据。

### 第16点越行，保存/加载确实改变数据

原加载在 `0x618a69` 读一字节点数，循环用1..count调用VF helper，未与15比较。
第一核第16次在 `0x618a4f` 读到0x06c4，即下一核心VF行的第一个值。
原helper把点号编码为 `(point << 27) & 0x78000000`，所以16编码成0、17编码成1。
count=255的合成文件也会驱动255次调用，逐次请求与上述掩码计算吻合。

保存片段同样没有15行上限。原 `0x616d53` 每次保存两个字节，但外层每核只推进30字节。
两核各提供16项合成查询结果 `[-7,-6,...,8]` 时：

1. 第一核第16项把8写到0x06c4。
2. 第二核第1项把-7写到同一地址。
3. 将这个缓冲直接交给原加载路径，第一核第16项读回-7，同时点编号在命令中绕回0。

这是执行原保存片段→原加载循环的往返反例，不是仅靠偏移推算。
查询函数的真实硬件返回域尚未核实，不能据此声称正常硬件保存必然产生16项；
加载端对文件点数无上限则已直接复现。合成保存256项还会把点数低8位写成0，
而保存循环仍写256项；后续加载看到的点数与已保存数据量不一致。

### VF整数换算保留32位溢出及分支顺序

原helper先执行32位 `imul offset,0xfa000`，即乘1024000后只保留低32位，
再用有符号整数乘法/移位计算除1000000向零取整的商。精确等价参考为：

```text
p = signed32(offset * 1024000)
q = trunc_toward_zero(p / 1000000)
negative = p < -999999
if negative:
    q = q & 0x3ff
if q > 0:
    q = q - 1
low32 = (negative ? 0x80000000 : 0) | ((q & 0x3ff) << 21)
high32 = 0x84000033 | ((core_id & 0x1fff) << 13) | ((point & 15) << 27)
```

负分支先做掩码，再进入共用的正数减1判断；不能调换这两个步骤。
60项完整helper场景覆盖15种有符号16位输入与4种点号，另有加载循环的1..255点观测。
下列结果均来自原指令，不是物理参数建议：

| offset整数 | 最终low32 |
|---:|---:|
| -2098 | 0x0c200000 |
| -2097 | 0xf3800000 |
| -1 | 0xffc00000 |
| 0、1 | 0 |
| 2097 | 0x0c400000 |
| 2098 | 0xf3a00000 |

±2098的乘法跨越有符号32位边界，随后用于符号选择的p已经反转。
没有原输入合法域，不能把这个整数算法原样作为新GUI的安全换算；也未把全部65536种输入都称为动态覆盖。

### 边界和失败状态

两个拓扑向量均有原std::vector范围检查，但发生在应用过程中。
例如当前核数2、core_ids只有1项：四笔固定请求和第一核三笔请求先执行，随后第二核才到范围异常边界，
没有前置事务校验或回滚。独立VF helper甚至先执行两笔percoreoverride请求，再检查core索引。
实验在原throw接口停止，不模拟完整C++异常展开或GUI恢复。

三个逐核轮询与VF中的查询、提交、最终写后轮询，都能在合成持续busy或读取错误时耗尽5000条指令预算。
预算停止不是原函数的超时返回。普通命令/VF的写失败、短写、定位失败、关闭失败不阻止后续流程；
VF最后一次额外读返回-1时也仍返回调用者。seek失败场景记录的是请求偏移，未声称设备实际定位成功。
原文件只交付0字节时，在受控零初始缓冲下仍走完第一核三笔零数据请求。

解释器在发现字段访问将离开6386字节缓冲时，于该原指令之前停止；此门禁属于研究工具，不能算作旧程序的校验。
本次146项没有触发该工具边界，越行案例的地址仍在整个配置缓冲内部。
完整结果为48项逐核段完成、65项独立helper返回、9项原范围异常边界、24项预期预算停止。
报告保留全部写请求、字段读写、VF参数、读结果计数/样本，以及完整合成设备文件I/O事件流的SHA；
未把重复的所有libc读事件逐项展开。

[146项观测](validation/legacy-nvl-cores-windows.json)；
[本地回归与源码哈希](validation/legacy-nvl-cores-local.json)。Windows新增8项回归全通过；
全部analysis为64通过/3跳过，port为26通过/4跳过。新实验接入workflow，当前修改尚未有新Linux CI或真机结果。

```sh
PYTHONPATH="$PWD/build/reference-tools" python3 analysis/tools/legacy-nvl-cores.py \
  --output build/nvl-cores.json
PYTHONPATH="$PWD/build/reference-tools" python3 -m unittest discover \
  -s analysis/tests -p 'test_nvl_cores.py' -v
```

这146项的终点为 `0x618aa5`；下节已接续多组ratio列表及其应用，时钟发生器/UFS、NGU、VF和OCTVB仍待推进。
保存端的真实Rd_PC_Ratio/VF查询、拓扑数组来源与刷新、后续字段及整体Save/Load对称性仍欠缺。
本轮只增加研究工具、fixture、回归、CI配置和证据，未修改旧ELF或生产GUI/HAL/模块/96字节ABI。

## 接续：64个ratio字节、当前配置路由与保存入口副作用

新增[原指令工具](../analysis/tools/legacy-nvl-ratios.py)、
[固定fixture](../analysis/fixtures/legacy-nvl-ratios.json)及[9项回归](../analysis/tests/test_nvl_ratios.py)。
fixture SHA为 `3866b2f640411b665750df660b7a14fc39f4b5705f63895dc0978bdd593030c1`，共6633原代码字节：

| 原函数/片段 | 地址 | 字节/边界 |
|---|---|---|
| Set_OcTurboRatioLimits | 0x245f70 | 完整401字节 |
| Get_OcTurboRatioLimits | 0x2c2020 | 完整413字节 |
| vector<int>扩容插入 | 0x229eb0 | 完整359字节；仅分配/复制/释放边界合成 |
| Save入口及ratio字段 | 0x615630..0x6168b4 | 4740字节，另含36个原QString清理分支共720字节 |
| Load接续 | 原入口0x6182d0..0x618ee6 | 复用既有fixture，停在读取时钟字段之前 |

拓扑及配置对象、QString转换返回值、Qt析构、文件流、分配器和所有设备I/O均合成。
没有执行真实Qt、原ELF进程或完整Save。原vector扩容代码此次实际执行，不以Python列表代替原循环。

### 四组文件字段如何进入命令

下表偏移相对6386字节配置缓冲，每列均8个无符号字节；名称只用“第一列/第二列”，不猜硬件单位。

| 组 | 第一列 | 第二列 | Set参数(kind, selector) | Load调用点 |
|---|---|---|---|---|
| 1 | 0x1638..0x163f | 0x1640..0x1647 | (false, 0) | 0x618c13 |
| 2 | 0x1648..0x164f | 0x1650..0x1657 | (false, 1) | 0x618cfe |
| 3 | 0x1658..0x165f | 0x1660..0x1667 | (true, 0) | 0x618dee |
| 4 | 0x1668..0x166f | 0x1670..0x1677 | (true, 1) | 0x618ee1 |

原Load逐字节零扩展，构造两个vector<int>，每组调用一次原Set，再清空长度并复用容量。
64次文件字段读取和4次实参已逐项记录；四组共尝试32次CPU0、MSR150写入。
在合成当前1核、VF点数0的完整Load前缀中，加上前置4次、逐核3次，共39次写入尝试。

原Set每组固定处理索引0..7，不读取第9项。每项low32为：

```text
(first[i] & 0xff) | ((second[i] & 0xff) << 8)
```

直接传入int向量的-1、256、257等值也只保留低字节，没有数值/顺序合法性校验。
它对两个向量分别执行at式范围检查，但发生在每项处理时：任意一列只有3项，则前三次写入后才到范围异常边界。
这不是Load中正常生成8项向量会越界的证据，而是Set独立接口的失败时序。

### 相同文件的命令路由依赖当前对象

原Load把 `control+0x38` 指向的NVL_MEM_CFG交给Set。命令使用对象字节+0xb10/+0xb11及qword+0xe18；
本段没有从ratio文件字段恢复这些值。令b10、b11表示两个原始字节，shift表示该qword：

```text
v = (b10 ^ 1)                 # selector == 0，结果仍为一个字节
v = b11                      # selector == 1
v = selector & 0xff           # 其他selector
d = (v << (shift & 31) << 13) & 0x00ffe000
Set.high = 0x8000002b | ((d | (i << 8) | (kind << 26) | ((i == 7) << 28)) & 0x1cffff00)
Get.high = 0x8000002a | ((d | (i << 8) | (kind << 26)) & 0x0cffff00)
```

这里只对原调用的kind=false/true给出语义；不能把+0xb10的XOR当成任意输入的布尔取反。
例如kind=false、selector=0、shift=0时，b10为0/1/255分别产生首项high
`8000202b/8000002b/801fc02b`。32位SHL只使用位移量低5位，shift=32与0相同。
240项实验覆盖选择值截断、位移/掩码和原始配置字节；同一文件配不同当前配置的Load也已验证。
配置字段的构造/刷新来源、真实合法域及硬件含义仍未恢复，不能据此断言正常机器会出现所有合成配置。
Set最后一项额外置bit28，Get没有这位；暂记为“末项标志”，不指定硬件提交语义。

### Get的额外读取、部分结果与失败传播

原Get先把两个输出向量的长度清零，再逐项发出low=0、high低字节2a的查询。
每项等待high符号位清零后，又调用一次Rdmsr，从这次缓冲的低两个字节分别追加到两列。
Get是查询接口，但它仍通过MSR写命令发起查询。

合成轮询回复0x1122、随后回复0x3344：正常追加0x44/0x33；第二次read失败或EOF时仍返回，
追加旧的0x22/0x11。只交付4或7字节的末次read也被使用，未检查是否完整读取。
Set同样有未检查的额外read。非busy的high=0x7fffffff亦未被本段解释为失败。

在索引3的轮询持续失败时，Get输出已丢弃原数据并保留前三项新结果；Set也已经尝试前四项写入。
Load第4组第8项轮询失败的实验中，前置4笔和ratio32笔请求均已发生，仍未到时钟字段，未观察到回滚。
write/短写/seek/close失败在后续合成ready回复下仍继续；持续busy、读失败、EOF及部分短读则可能耗尽实验预算。
这说明原调用者如何处理返回值，不代表实际写失败后硬件一定返回ready或设置成功。

### 保存先发命令，64个界面值再截断入文件缓冲

这次从原Save真实入口执行，尚未读取任何ratio控件值就调用percoreoverride_en，
尝试MSR150的high=`80000014`和`80000015`两笔请求。后者low取合成查询回复再OR8。
因此原保存入口带有设备命令副作用；不是只向文件复制已有内存。前置轮询持续失败时，64个字段一个也未生成。

随后从64个原Ui成员调用QLineEdit::text、QString::toUInt(nullptr,10)，把返回值的AL存入上表字段。
它没有请求转换成功标志；本实验合成Qt返回值，不声称已执行真实文本解析/控件验证。
值256/257/65535/0xffffffff分别存成0/1/255/255。refcount=-1及1的原内联清理分支均已覆盖。

用64个合成返回值 `i*257 (i=0..63)` 执行原Save前缀，生成的64字节为0..63；
再将这个内存缓冲交给原Load，32笔ratio数据精确对应两列配对的低字节，丢失的高字节不会恢复。
这是原字段生成→原字段消费的往返证据；实际文件写入及Save其他字段不在此次往返范围内。
加载交付0字节且未交付区预置0时，仍走完32笔ratio写入，不能把尚未读取的字段视为有效默认值。

### 验证与下一入口

[240项Windows报告](validation/legacy-nvl-ratios-windows.json)包含193项原函数返回、
6项范围异常边界、17项预期预算停止、12项Load到ratio终点、12项Save到字段终点。
这些是行为刻画计数，包含缺陷反例，不是240次硬件成功。9项新回归及既有测试结果见
[本地验证记录](validation/legacy-nvl-ratios-local.json)。实验已加入CI配置，但当前修改未运行新Linux CI或真机。

```sh
PYTHONPATH="$PWD/build/reference-tools" python3 analysis/tools/legacy-nvl-ratios.py \
  --output build/nvl-ratios.json
PYTHONPATH="$PWD/build/reference-tools" python3 -m unittest discover \
  -s analysis/tests -p 'test_nvl_ratios.py' -v
```

该阶段下一入口为 `0x618ee6`；下节已继续至完整Save/Load调用者返回，并接续外部时钟线程。
本轮补充研究、反例与持续验证，没有修改旧ELF、生产GUI/HAL/模块或96字节ABI，旧程序的校验和恢复缺陷仍在。

## 接续：完整存取调用者、UFS、全局VF与OCTVB

[新工具](../analysis/tools/legacy-nvl-apply.py)执行完整原Save（0x615630，11413字节）和Load调用者，
新增[22段原函数fixture](../analysis/fixtures/legacy-nvl-apply.json)共23941字节，SHA为
`c19d09291320ff3c4affb89a6d3a3692e0c6fc3909e3a6ecc02e0bf23ed2c1ba`。
复用前述前置序列、逐核、ratio及NGU/MMIO原代码；本次执行真正的Rd_PC_Ratio、两个VF查询、
OCTVB构造/查询/析构和Wr199，未用预先生成的Python向量替代这些查询循环。

完整调用者返回不等于所有调用闭包已恢复：Qt、文件流、配置/拓扑对象和设备I/O仍合成；
checkbox设置不发Qt信号，refresh仍为记录后返回的显式边界。此工具中的两个9595调用也是边界，
下一节的独立工具再执行其原函数和线程。异常展开、真实线程竞争、实际磁盘/设备均未验证。

### 完整Save的输出不全部来自已赋值字段

原Save向ostream传6386字节，但没有在入口初始化整个缓冲区。用相同2核、每次查询2个VF点的合成输入，
原指令只给172个字节赋值；其余6214字节保持实验预填值。0x00..0x1f头32字节也没有赋值。
预填0x5a与0xa5的两次运行中，所有已赋值字节相同，所有未赋值字节分别保持0x5a/0xa5，
随后均进入同一ostream写出调用。报告逐段保存已赋值/未赋值的半开区间。
这证明该路径会把未赋值的缓冲区字节交给文件流；没有读取或宣称泄露任何真实进程秘密。

保存对话框出现在设备查询之后。当前1核、查询2点的实例在弹出对话框前已经尝试28笔MSR写请求，
其中包含查询命令及入口的override修改。取消对话框仍然已经发生这些请求。
Qt文件打开失败提示`File not saved`；C++流打开失败则直接返回，既不写数据也没有同样的错误提示。
模拟ostream写入失败置badbit、或filebuf关闭失败触发原ios.clear，最终仍出现`Saved!`。
这些错误状态属于合成流，结论是原调用者没有把该状态纳入成功提示条件。

### 后半段字段及命令顺序

| 文件偏移 | 原Load消费行为 |
|---|---|
| 0x20/0x22/0x24 | 三个u16除以100.0，0跳过；第一个调用ARL Bclk(false)，第二个按当前外部时钟标志走ARL(true)或9595 CPU，第三个仅外部标志为真时走9595 PCIe |
| 0x1626/0x162a/0x162e | u32写MSR150，high分别80000111/80000611/80000711 |
| 0x1637 | u8交NGU；其查询后再次发80000711，先前0x162e写入的值随后又被更新；原NVL MMIO及607/608请求链一起执行 |
| 0x1632 | u32写MSR150，high=80000811 |
| 0x168e..0x1691 | 两组UFS，第一组取168e/1690，第二组取168f/1691；两次MSR620读后改写 |
| 0x1678/0x1680/0x167c/0x1684/0x1688 | u32写MSR150，high依次80000015/17/19/1b/21 |
| 0x1692 | 设置checkbox；信号触发的间接操作不在本实验范围 |
| 0x1693/0x1694.. | u8全局VF数量、连续有符号16位offset，逐项调用Wr_VFPoint_offset_nvl |
| 0x16b2..0x18f1 | 按当前OCTVB向量长度复制；之后Wr199、析构、refresh及Applied提示 |

UFS原setter（0x245ce0）忽略bool参数，selector<=0取cfg+0xb14，否则取+b18，
经过内嵌My_Processor_Cores的映射取得CPU。读MSR620后：

```text
new_low = (read_low & 0xffff0000) | ((minimum & 255) << 8) | (maximum & 255)
new_high = read_high
```

没有上下界、minimum/maximum顺序或读取成功检查。合成read失败时，原叶函数仍复制旧栈缓冲，
此实验受控旧值0xa5导致写出low=a5a50b29、high=a5a5a5a5；不能把失败输出当作稳定的0默认值。
getter（0x245c70）返回低字节、次低字节两个int。Full Load在UFS、后续policy、全局VF或Wr199阶段
write返回-1、而后续读取合成ready时，仍走到`Applied!`。

### 真实VF查询证明16点不是仅由损坏文件构造

原check_vfpt_nvl（0x393530）和check_vfpt_percore_nvl（0x393880）最多查询16项，
查询回复的high低字节非0才提前结束。原Save直接按返回长度保存，没有将16限制到文件每行的15槽。
合成第一核16个0、第二核16个2的原查询回复，执行完整Save后再交给完整Load：
第一核第16个值被第二核首值2覆盖；全局第16点则与OCTVB起始0x16b2重叠，在此实例中读到86。
16项数量依旧保存，Load继续应用覆盖后的值。全局数量255也无15项上限，按255项执行；
当前文件布局使这些读取落入后续字段，而非自动拒绝。无效点编号仍有前文记录的低4位回绕。

### OCTVB加载值在提交前被销毁

原调用顺序为OCTVB构造（0x39d650）、get_percore（0x38b040）、get_trl（0x38b9a0）、
复制文件数据、Wr199（0x37ebd0）、析构（0x5fa350）。完整Load没有调用set_percore/set_trl。
析构738字节只调用释放函数；Wr199只按逻辑CPU循环写MSR199的low=ff00/high=0，未读取OCTVB对象。

对照实验仅将0x16b2..0x18f1换成另一套字节：复制前对象相同，析构前向量不同，
但整条MSR/MMIO请求序列完全相同，均提示Applied。结论限定在已执行路径及上述显式refresh/Qt边界；
不是由截图或函数名字推断“已应用”。当前拓扑超过文件固定容量时还存在越界：
合成130个拓扑项的例子在原地址0x619452尝试读取文件偏移6386，由研究工具主动停止。
该停止是工具边界，原程序没有此处的容量检查，也不能据此断言某台真实NVL机器拥有该拓扑。

### 时钟字段的数值转换

Save对三个Qt合成double结果乘100.0，CVTTSD2SI转换为有符号32位，再取低16位：
100.25/101.5/99.75保存为10025/10150/9975；655.36/-1/1e12保存为0/65436/0。
溢出的0来自x86转换无效值80000000的低16位，不是显式范围校验。
ARL Bclk原helper（0x379a00）先查询high=80000222或80000022，再把输入乘1000.0，
经有符号32位转换取低21位，与回复高11位组合，写high=80000223或80000023；轮询仍可无界。
这里只记录数值和位型，未借函数命名指定真实硬件单位或合法域。

[96项报告](validation/legacy-nvl-apply-windows.json)包含90项返回、5项预期轮询预算停止、1项文件容量边界；
[11项回归](../analysis/tests/test_nvl_apply.py)覆盖完整调用、未赋值导出、流失败、OCTVB丢失、VF覆盖、
UFS旧值、时钟截断及提前成功。它们描述旧程序缺陷，未修改原ELF或生产硬件路径。

## 接续：9595外部时钟、SMB路由和分离线程

[时钟工具](../analysis/tools/legacy-clock-9595.py)及[固定fixture](../analysis/fixtures/legacy-clock-9595.json)
补上原先两个时钟边界，包括byte读写、prologue、分频换算、查询、步进、Apply、构造/析构、
std::thread原thunk和switch_to_button。fixture SHA为
`f234f4cad41b7b0b453e62cd4ef850c4358a682b595ff71e87458fca1f354f65`。
SMB/EC后端、其对象构造/析构、线程创建与调度、usleep仍合成；原线程入口/工作函数实际执行。

| 原函数 | 地址 | 已执行行为 |
|---|---|---|
| wrbyte / rdbyte | 0x247640 / 0x247990 | 16位寄存器号交换两字节，先command=d0选择，再command=d2读写 |
| prologue | 0x247a70 | 写40b=10、41b=10、700=fe、706=6e；Get操作也先执行 |
| update_fodiv | 0x2476f0 | 按5000/input计算整数及逐级256进位的小数，混合binary64/binary32；写1e/1d/1c/1b，input=0特判88/0/0/0 |
| get_cpu / get_pcie | 0x247dc0 / 0x247eb0 | CPU读438..435、PCIe读433..430，以1、1/256、1/65536、1/16777216组合；除数0返回5000，其他返回5000/除数 |
| get/set_button_step | 0x247ac0 / 0x247bd0 | Set先向下量化到两位小数，按阈值选低3位档位与比例，计数只做有符号65535上限；Get向上量化到两位小数 |
| apply_pcie / apply_cpu | 0x29c950 / 0x29cb10 | 原寄存器序列、清ready字节、构造含this指针的线程状态、start并detach，调用者不等待工作函数 |
| thread thunk / switch_to_button | 0x22ec00 / 0x247930 | double延迟转u64，再以低32位交usleep；寄存器切换后置object+20为1 |

对象+1为0走EC，1走MB_SMB，其他值走AMD包装器；构造器（0x25e240）却只为1、2分配相应后端。
本报告单独记录3/255构造时两个后端指针均为0，不声称已执行空指针后的真实SMB后端。
正常三路均保持默认设备地址d2，wrbyte把data截为低8位，忽略后端错误返回。

数值反例：input=100.01生成49/254/184/64，回读得到binary32 `0x42c8051f`；
input=-1仍生成120/0/0/0，未拒绝负值。步进-1写20=c9、14=5d、15=fe，读回正数；
没有下限校验，不能把这些值解释成可用硬件设置。

Apply以缓存值与目标值的binary32差值转double，取绝对值乘26.2作为线程延迟。
缓存为0时才调用原get_cpu/get_pcie；Apply及工作函数本身不更新这两个缓存。
目标101、缓存100产生26.2，再由原thunk截成26；目标1e12的例子把u64延迟26199999892684
缩为usleep参数699387084。CPU工作函数写20=7d再写最终值；PCIe多写一次20=3d。
最终值是原20低3位OR c8。SMB和usleep均返回失败的模拟中，仍执行后续切换并置ready=1。

三种后端的完整原NVL Load中，两次Apply均替换为这些原函数；在“主调用者先运行、工作线程随后运行”
的受控调度下，`Applied!`生成时有两个工作线程尚未执行、ready=0。之后再执行两个原thunk及工作函数。
这证明调用者没有等待两项完成，也可能提前提示成功；不是所有真实调度都必然先显示提示。
没有模拟真实竞争、对象提前析构、线程创建异常或线程间交错；refresh和Qt信号边界仍存在。

[125项时钟报告](validation/legacy-clock-9595-windows.json)和
[8项回归](../analysis/tests/test_clock_9595.py)保留寄存器操作、SMB参数、线程状态、延迟及提示时序。
完整本地回归及当前源文件哈希统一见[验证记录](validation/legacy-nvl-apply-local.json)。

```sh
PYTHONPATH="$PWD/build/reference-tools" python3 analysis/tools/legacy-nvl-apply.py --output build/nvl-apply.json
PYTHONPATH="$PWD/build/reference-tools" python3 analysis/tools/legacy-clock-9595.py --output build/clock-9595.json
```

该阶段定位的配置构造入口已继续到下一节。完整拓扑来源、refresh与Qt信号、实际SMB/EC后端
以及对象/线程生命周期仍是未完成范围。

## 接续：构造器中的拓扑来源与实际路由

[拓扑工具](../analysis/tools/legacy-nvl-topology.py)新增[14段、3553原代码字节](../analysis/fixtures/legacy-nvl-topology.json)，
fixture SHA为 `488ab3874cf9a711723af22264575cd928849f829d3e520c46ca9ace4680dd2a`。
执行NVL_MEM_CFG构造中的0x2bc5e0..0x2bcbbc及两个旁路、PM解码、实例标识计算和原vector扩容。
这仍是构造片段：之前的常量表、原栈帧及零初始化字段由工具准备，hwloc拓扑、两个子构造器和设备回复合成；
结束于后续核心/掩码表生成之前，未把132837字节大构造器算作完整恢复。

### PM字段由原MSR读取形成，另外两个查询是空函数

NVL get_pm_logical_id（0x245c10）直接跳到GNR同名实现（0x2411f0）。
它先调用get_Group，但没有使用该返回值；随后get_Processor_Mask取得当前CPU号，
经原RdmsrTx读取该CPU的MSR54。只使用低32位，三个输出为：

```text
first  = (low >> 11) & 31
second = (low >>  3) & 255
third  = low & 7
```

原构造分别存入+c28、+c40、+c58的int向量；输入processor group=0/1/65535均不改变同一CPU映射的设备路径。
Group和Mask两个访问器各自有向量范围检查，非法索引先到原范围异常边界，还没有MSR读取。
读取失败没有上报到构造器：第一CPU回复800、第二CPU读取失败的实验中，两项都生成first=1及instance=256。
原读取叶函数沿用前次栈数据，因此后一个CPU的标识可能重复前一个。

NVL get_cha_mesh_id（0x245c20）和get_numccd_iod（0x245c60）均只有ENDBR64/RET，
没有I/O或输出赋值。调用前后设定的三个输出槽完全相同。构造片段却将CHA槽位内容追加到+c70/+c88/+ca0。
准备栈字节5a/a5的两次实验中，三个向量各自保存5a5a5a5a/a5a5a5a5；PM向量不受这项种子改变影响。
这是“没有生成新CHA查询结果、沿用先前临时槽”的证据；未执行大构造前半段，
不把真实旧字节具体来源或值说成已经确定，更不能把空函数视为成功返回有效CCD/mesh信息。

### 实例标识、ratio标志和UFS CPU索引

原get_instance_id（0x28abe0）在非空向量路径按索引检查三个长度后计算：

```text
instance = (first << 8) | (second << 2) | (third & 3)   # 32位运算
```

构造把结果追加到+dd8向量，接上前文逐核命令使用的标识来源。
third的第三位丢弃；second高两位与first低位重叠。MSR低值800与200都得到256，0与4都得到0。
这是编码可重合的原指令结果；未恢复真实硬件合法域，不能仅据这些合成值认定真实设备必然发生标识冲突。
当+c28为空时，get_instance_id会进入My_Processor_Cores重新构造路径；本节旧工具在其入口明确停止。
下节新增工具执行该原构造及析构，接续到get_instance_id返回或原范围异常，旧报告保留原范围。

构造原指令在0x2bc663将+e18置8。first=0/1/其他分别置+b10/+b11/+b12；
type=0或1的UFS索引仅在当前值为0时写入当前循环索引。然而索引0也是有效值：
first序列[0,0,1]使+b14最终变成1、+b18为2，而非保留第一个type=0的索引0。

把这个原构造对象直接交给原ratio/UFS setter，CPU映射为[3,9,15]时：

| selector | ratio首项high | UFS MSR620实际路径 |
|---|---|---|
| 0 | 8000002b | /dev/cpu/9/msr |
| 1 | 8020002b | /dev/cpu/15/msr |

这里没有把构造结果抄入新的模拟配置对象，两个setter继续使用同一对象。
first序列[0,1,0]还使+b08计数字段得到3；代码按类型变化累计，并非对不同类型去重计数。
全部其他类型的片段路径则在末尾将该计数至少置1。字段真实硬件名称及后续表的解释仍未恢复。

[130项报告](validation/legacy-nvl-topology-windows.json)包含71项helper返回、52项到构造片段终点、
6项原范围异常和1项拓扑重建边界；这些不是硬件成功计数。
[8项回归](../analysis/tests/test_nvl_topology.py)及所有既有检查见[最新本地验证](validation/legacy-nvl-topology-local.json)。
当前总计126通过、7项Linux条件跳过，无失败/错误；新增CI步骤尚无新云端执行结果。

```sh
PYTHONPATH="$PWD/build/reference-tools" python3 analysis/tools/legacy-nvl-topology.py --output build/nvl-topology.json
```

本节完成时的接续入口包括0x2bcbbc之后的核心/掩码表、My_Processor_Cores构造、两个子构造器和refresh。
其中CPU拓扑构造已在下节推进；其余入口与其他面板仍列在覆盖台账中，项目尚未全部解析完毕。

## 接续：完整CPU拓扑构造与NVL空表重建

[CPU拓扑工具](../analysis/tools/legacy-cpu-topology.py)新增[16个原函数、8497代码字节](../analysis/fixtures/legacy-cpu-topology.json)，
fixture SHA为 `a6e5146ff69ea30fe6151ef8c7de37d1ea4812ffe862a89080515fd2c3147b51`。
执行完整My_Processor_Cores构造（0x4cdad0、4475字节）和析构（0x21e5b0），包含原vector增长、
getlogicalcpu、thread_reveal、get_intel_coretype、isIntel、get_cache_size、CpuidTx及set_process_affinity。
只在sysconf/hwloc/sched_setaffinity、CPUID叶和libc/MSR叶处注入回复，没有改变主机亲和性或运行原ELF。
分配异常与C++异常展开未执行；原范围异常停在throw调用。以下结论限定于记录的分支及输入。

### 对象字段和CPU编号生成

偏移相对于My_Processor_Cores对象；NVL_MEM_CFG内嵌对象位于+30，不能把两者偏移混用。

| 对象偏移 | 原构造赋值/含义 |
|---|---|
| +00 | sysconf(0x54)返回值的低32位；失败值-1也直接保存 |
| +10 | u16向量，按hwloc查询得到的计数追加0；get_Group读取它 |
| +40 | 核心分类byte向量；初始按是否等于CPU0的类型，NVL/特殊分组阶段改为类型是否为40 |
| +58 | 初始步进标记bit向量；计数相等时全0，不相等时同CPU0类型的项置1 |
| +80 | CPU编号u32向量，get_Processor_Mask读取它，并非位掩码整数 |
| +98 / +d0 | 初始分类计数；NVL/特殊分组重新计为非40/40类型项数 |
| +a0 | 映射CPU的CPUID.1f.0 EDX位7..4，仅保留4位 |
| +b8 | 初始为该EDX位3；NVL/特殊分组阶段改写为分组编号 |
| +d8 | 顺序分组编号向量 |
| +f0 | CPUID.1f遍历中最后一个type=2条目的EBX低16位 |
| +108 | 映射CPU的CPUID.1a EAX高8位 |
| +120 / +148 | 类型为20且缓存查询第四输出为0时置位及累计数量 |
| +150 / +14c | +d8相邻分组变化处的首项索引向量及其长度，不是最大分组号加1 |

逻辑数与hwloc计数相同时，+80为0..N-1。不相等时，先用CPU0的类型作比较基准：
相同类型追加一个标记后，扫描CPU编号加2；不同类型加1。再按这些标记累计生成+80。
这包含“同类项按相邻两个逻辑CPU成对”的排列假设，没有从OS亲和性集合或CPUID关系重建配对。

原指令反例：logical=6、hwloc=4、类型[40,40,40,40,20,20]生成[0,2,4,5]；
改为[20,20,40,40,40,40]时，初始分类得到5项而CPU映射只有4项，访问索引4触发范围异常。
这里的40/20为十六进制类型字节，实验是合成排列，不宣称这些具体排列必然出现在真实NVL机器上。
等计数0/1/2/3/4/8/63/64/65均覆盖，65项验证了原bit向量跨64位边界增长及11个非空缓冲区的析构释放。

### hwloc失败及亲和性错误传播

构造在0x4cdd3d调用hwloc_topology_init。成功后才赋值R12d；失败跳到0x4cdd61，
随后把传入的R12d继续当计数使用。相同logical=4、相同CPUID/MSR回复，只改变调用前R12：

| 传入R12 | 原结果 |
|---|---|
| 0、1、3、5、8、-1 | 到达原范围异常，已生成的向量长度不同 |
| 2 | 返回，CPU向量[0,2] |
| 4 | 返回，CPU向量[0,1,2,3] |

因此不能把初始化失败等同于“返回空拓扑”。hwloc_topology_load失败也继续查询核心类型并走范围异常；
在该throw边界前没有topology_destroy调用。depth=-1/-2路径先destroy再出现缺少CPU映射的范围异常。
这些是原调用序列证据；异常展开及真实hwloc分配行为没有模拟，未据此宣称已经验证全部资源泄漏路径。

set_process_affinity（0x36fc10）清零固定128字节集合，只给编号0..1023设置一位，
负数或1024送出空集合；调用sched_setaffinity(0,128,mask)后丢弃返回值。
CpuidTx（0x3abd30）无论亲和性是否成功都继续CPUID，并返回1；该链没有保存/恢复此前集合。
isIntel（0x4b1290）还固定选择CPU1执行vendor查询，即使构造只有一个逻辑CPU。

模拟将当前CPU固定为0，令选择CPU1失败：CpuidTx仍返回1，返回的是CPU0的类型20。
完整四核构造在全部选择失败时，把原本[20,40,40,40]记录成[20,20,20,20]。
真实调度器可能迁移线程，本实验只证实没有检查失败及可产生错误归属，不预测现场会停在哪个CPU。

### CPUID计数、缓存分类和分组

0x4ce1b0查询+f0时直接传入循环索引i；随后0x4ce003/0x4ce093查询EDX及类型时，
使用get_Processor_Mask(i)。对[0,2,4,5]映射，前者查CPU[0,1,2,3]，后者查CPU[0,2,4,5]。
每个CPU注入不同EBX计数1..6时，+f0实际得到[1,2,3,4]，确认两套CPU索引未对齐。

CPUID.1f只在ECX位15..8为1..10时继续遍历；type=2时覆盖计数，保留EBX低16位。
没有type=2则计数0；重复type=2时最后一项覆盖前项。未见子叶数或时间上限，
持续返回有效type的实验在工具12000指令预算停止，不被计作原函数正常返回。

缓存helper（0x4b1330）按CPUID.4遍历，以EAX低4位为0作为结束条件；由EAX位7..5选输出槽。
四个输出先置0；每项按下式累加到level=0/1/2/3的槽，遇到第一项level=3立即返回：

```text
((EBX >> 22) + 1) * ((EBX & 0xfff) + 1)
* (((EBX >> 12) & 0x3ff) + 1) * uint32(ECX + 1)
```

乘法使用64位，ECX+1先按32位回绕；ECX=ffffffff时该项得到0。
本节只恢复原公式，未增加任何新GUI硬件字段。类型20且第四输出为0时设置+120位与+148计数，
即使GLOBAL_IS_NVL=0也会进入另一套分组算法；不能把“不支持/空查询”与真实没有缓存区分开。
缓存条目持续不终止时同样没有原迭代上限，另一项实验由指令预算停止。

NVL分组还读取映射CPU的MSR54比较type/middle字段。回复[0,800,0,800]时+d8为[0,1,2,3]；
第二次read错误或EOF后复用旧值，变为[0,0,1,2]，构造仍返回。非NVL普通分组对连续相同EDX位3，
四项后分组号加2；九项例子得到[0,0,0,0,2,2,2,2,3]，+150为[0,4,8]、+14c为3。
原分组号并不保证连续；这些原位操作没有被替换为推测的物理拓扑模型。

### 原重建及同对象的设置路径

get_instance_id空+c28路径现在执行原My_Processor_Cores构造、PM/CHA调用、六个向量追加和原析构，
接续至原函数返回。回复[0,800,808,809]时，各索引依次返回0、256、260、261。
请求索引-1/4以及空机器仍触发原范围异常；这几项均已执行临时拓扑析构。
CHA空函数的旧槽问题仍存在，没有因执行拓扑重建而得到有效查询结果。

另一条链使用完整构造得到的[0,2,4,5]对象，接续上一节NVL构造片段，再交给原ratio/UFS setter：

| 数据/动作 | 观测结果 |
|---|---|
| 映射CPU的MSR54 | [0,2,800,801] |
| +dd8实例向量 | [0,2,256,257] |
| +b14/+b18 UFS索引 | [1,2]，索引0哨兵覆盖仍在 |
| 两个selector的UFS目标 | /dev/cpu/2/msr、/dev/cpu/4/msr |

没有将输出复制到另一份模拟拓扑；同一原对象贯穿这条链。NVL大构造先前栈帧和其他字段仍由工具准备，
两个子构造器仍隔离，结束点仍是0x2bcbbc，不能把这个集成实验记作完整NVL_MEM_CFG构造。

[134项报告](validation/legacy-cpu-topology-windows.json)为113项返回、19项原范围异常、2项预算停止；
[13项回归](../analysis/tests/test_cpu_topology.py)覆盖上述关键路径。
完整本地检查见[CPU拓扑阶段验证](validation/legacy-cpu-topology-local.json)。CI新增步骤及产物配置，尚无该批云端结果。
本轮仅固化研究和缺陷反例，未修补原ELF或将未经硬件验证的算法加入生产GUI/HAL。

```sh
PYTHONPATH="$PWD/build/reference-tools" python3 analysis/tools/legacy-cpu-topology.py --output build/cpu-topology.json
```

0x2bcbbc之后的NVL核心表在下节继续；两个子构造器、0x5fb110 refresh及Qt信号仍是下一批入口。
完整配置前段、其他面板、真实OS拓扑/设备以及线程生命周期仍未完成。

## 接续：最后的核心表与相邻字段覆盖

[核心表工具](../analysis/tools/legacy-nvl-coremaps.py)新增[3段、1075字节](../analysis/fixtures/legacy-nvl-coremaps.json)，
fixture SHA为 `fe8476d51d26c0529d51059b5693c51e4a0612a7a5c2b310b4e0b29e50171e06`。
执行0x2bcbbc..0x2bcfac及两个旁路，停止于大构造器的栈校验/返回序列之前。
其中9项实验由完整原CPU构造接到NVL路由，再直接进入这段表生成；其他案例准备字段以隔离边界。
没有执行大构造前半段、两个子构造器或真实OS/设备叶，不能据此宣称整个NVL构造已恢复。

该段先置+b0c=1，calloc(0x350,1)，把返回指针保存到+198。注入calloc返回NULL，仍走到片段终点，
本段没有使用该指针或检查失败；这里只确认未在此处拦截，不推断后续使用者是否会崩溃。

计数循环消费+70分类字节、+c28类型int、+108分组int以及+150排除bit集合。
后两个来源已对应上一节CPU对象+d8和+120。+ae8/+aec累计分类为1的两种类型；
+af0/+af4累计分类不为1且未排除的两种类型。跨分组时按分类分别累计+af8/+afc和+b00/+b04，
再把两类分组总数写到+1e0/+1e4。类型0或+b08≤1走第一组，类型1走第二组，其他类型不增这些计数。
这些计数使用相邻分组变化，不能理解为对全部ID去重。

第二个循环跳过排除位，写入下列表；每项都是两个32位数、步长8。
“邻接前可容纳项数”来自两个原store基址的差值，不冒充已恢复的C++数组声明。

| 基址 | 内容 | 邻接前可容纳项数 |
|---|---|---|
| +1e8 | [原循环索引, 原分组ID]，所有未排除项 | 64 |
| +3e8 / +5e8 | [分类内相邻分组变化处的索引, 新分组序号]，分别用于非0/0分类 | 各64 |
| +7e8 / +868 | [首次索引, 新分组序号]，分别用于第一/第二类型组 | 各16 |
| +8e8 / +968 | [首次索引, 类型组内序号]，非0分类 | 各16 |
| +9e8 / +a68 | [首次索引, 类型组内序号]，0分类 | 各16 |

原写入处没有这些相邻区域的边界判断。工具逐条记录PC、所属表、计算索引、实际对象偏移和写入值，
不会通过扩大表间隔或截断循环掩盖原写入。

确认的反例包括：

- 17个不同分组、分类全1：+7e8的第17项写到+868/+86c；+8e8的第17项写到+968/+96c。
  原写入PC分别为0x2bcf6a/0x2bcf72和0x2bcf84/0x2bcf8c，均继续执行到片段终点。
- 完整原CPU构造输入logical=33、hwloc=33，CPUID每组计数2，得到17个分组，接入同一NVL对象后同样有4笔邻表写入。
  最后一项为[32,16]。这条反例不依赖手工灌入任意分组数组，但硬件回复仍然是合成输入。
- 分类全0、类型全1、17个不同分组：+a68第17项写到+ae8/+aec，将原本为0的两个计数都变成16。
  原PC为0x2bce4f/0x2bce3f；先前得到的总数字段与被覆盖的计数不再一致。
- 65项、分类全1、逐项不同分组：+1e8第65项进入+3e8；另外的表写入把+ae8从65改为64，并把原本0的+aec改为64。
  所有写入发生在隔离的模拟对象中，没有执行真实内存破坏。

排除集合按64位字读取，覆盖63/64/65边界。65项全部同组并排除索引64时，+1e8只有64项，
没有邻表写入。这说明是否发生覆盖同时取决于未排除项数、分组变化和类型分类，不能简化成一个统一核数阈值。
NVL真实支持范围与各平台可能出现的拓扑尚未确定，本节记录可复现的软件边界缺失，不声称每台机器都会触发。

[45项报告](validation/legacy-nvl-coremaps-windows.json)均到达片段终点，包括记录邻表写入的反例；
[6项回归](../analysis/tests/test_nvl_coremaps.py)覆盖相邻表/计数覆盖、同对象构造链、bit64和NULL分配。
本地总计145通过、7项Linux条件跳过、0失败/错误，见[核心表阶段记录](validation/legacy-nvl-coremaps-local.json)。
两份新fixture共9572代码字节与固定原ELF一致，22个表store绑定核对通过。原ELF和生产代码未改，原缺陷尚未修补。

```sh
PYTHONPATH="$PWD/build/reference-tools" python3 analysis/tools/legacy-nvl-coremaps.py --output build/nvl-coremaps.json
```

拓扑之后的这段常规表生成已有动态证据；大构造前置常量/对象初始化、两个子构造器、
异常展开、refresh、Qt信号及后续表消费者仍需继续。最后的栈收尾没有被记作已执行。

## 接续：子对象、寄存器描述与移植契约

本阶段单独执行两个原版子对象构造器，补齐上一阶段仍隔离的业务体，但尚未把它们接回整个NVL大构造。
[工具](../analysis/tools/legacy-nvl-components.py)新增[25个函数、25511代码字节](../analysis/fixtures/legacy-nvl-components.json)，
fixture SHA为 `061086b4f49168c560538572d541f006ad38c3ceb9ef7b140518f9c3078102b5`。
除两个完整构造器外，执行原时序析构、get_reg、getval_frommem2、11个nova_lake_cpu方法，
复用原MSR包装、32位MMIO请求链以及原vector/string构造和增长。
PCI查询、libc/分配、MSR结果、MMIO邮箱与64位最终读取叶仍为合成边界。

提取时发现多个编译器生成的string构造器同名，不能按符号名最后一项选择。
公共提取器新增可校验的地址指定，本组采用实际CALL指向的0x22eeb0；不指定地址的既有Apply提取结果保持逐字节一致。
两份fixture均重新从固定原ELF生成并核对，不以重写的Python公式代替原指令执行。

### 时序对象与125条描述

`NVL_MEMTWEAKIT_Timings::C2`位于0x2958f0，完整常规路径创建字符串/数值表并采样MMIO；
`D2`位于0x246120。一次正常构造后的原析构完成242笔合法、无重复的buffer释放。
异常展开、分配失败和Qt消费路径没有包含在该结论内。

对象+0x198为125条四元组 `[寄存器偏移, shift, stored_width, mask]`；+0x218另有44条32位四元组。
这些表及各原标签集合已导出到[机器可读契约](../analysis/contracts/nvl-components.json)，并保留源函数地址和代码哈希。
125条主描述的mask均与记录的位宽/shift相符，但getter本身不使用stored_width。
主表和辅助表不能互相替代，例如主表的0xe000取低8位，辅助表相应项取bit10开始的8位；
主表CR描述为0xe088的bit1，辅助表则为bit3。标签到显示值的实际绑定仍须核对stream_regs3/sagv_timings，
不能将两套集合按顺序拼接后宣称面板已恢复，也不把名称直接当成硬件定义。

0x246d00的get_reg实际行为为：

```text
address = RW_MMIO.base + u32(object[0x1dc]) + u32(object[0x1e0]) + descriptor[0]
value   = (u32(read32(address)) & u32(descriptor[3])) >> (descriptor[1] & 31)
```

两项32位对象偏移先零扩展，地址按64位相加。全部125条描述各用0、0xffffffff、0xa596d35b三种回复执行，
共375项原getter实验，同时核对实际96字节请求地址和返回位域。
负索引/索引125在I/O前报范围异常；人为缩短内部描述到1–3项时，先读取硬件，再在读取mask前报范围异常。
空描述则在I/O前拒绝。新实现应在发请求前验证整个描述，不复制这种部分执行。

构造器读取0xe088和0x1e088各两次，分别采样bit4/5；其中任一命中会设置对象首字节。
这不是单次一致快照，实验保留两次回复变化。0x12904低2位控制两个控制器的存在标志；
0xd9c0/0xd9c4及0x1d9c0/0x1d9c4的低4位填充两组rank标志。
32组组合同时覆盖对象初始字节0/0xa5，避免把模拟内存恰好为零当成原初始化。

所有MMIO值为零时，22个标志全零，但地址偏移仍选为[0x10000,0x800]，之后get_reg继续发读请求。
只置第二控制器存在位且所有rank位为零时，fallback把该组前三个标志及第一个rank置1，
却保留0x800偏移；第一控制器的相应fallback会清零此偏移。此处只记录不同软件行为，未判断真实机器应选择哪个通道。
原32位邮箱收到高32位含errno的完成字仍持续等待；注入write返回-1但done=1时则仍继续构造。

### CPU子构造器与查询的副作用

`nova_lake_cpu::C2`位于0x246f60。它保存RW_MMIO指针、查询PCI 8086:461d，并采样64位0x12908和0x5f58。
0x12908读数存入对象时只保留低32位；PCI查询返回-1仍保存为0xffffffff。
构造器随后通过原MSR包装向CPU0的MSR0x150发送两条low=0命令：high分别为0x80000205和0x80000005。
每条等待high bit31清零，再额外读取一次，没有原超时。
busy、读取错误、EOF、4/7字节短读或打开失败均能使第一条命令处持续等待，实验由指令预算停止。

第一条查询曾写入+0x25，但后续指令覆盖该值；最终+0x24..0x26为
`[0x5f58.bit0, !0x5f58.bit1, !0x5f58.bit1]`。
16组输入核对查询结果0/1及不同忙周期均不改变这个最终关系。因此“对象创建”和“设备探测”应成为新实现的两个步骤。
名称含get的路径也可能写查询命令，不能仅按函数名归入无写入刷新。

0x246e00的getval_frommem2则有不同策略：发送
`0x8000001e | (u8(byte1)<<8) | (u8(byte2)<<16)`，先读一次，再最多补100次。
返回`(reply_low & u32(mask)) >> (shift & 31)`，没有独立超时/失败标志。
持续busy或4/7字节短读时，101次后仍返回合成读到的低32位；读取错误/EOF/打开失败路径则返回初始化的0。
例如mask=0x1fffff0ff、shift=36、reply_low=0x89abcdef，持续busy后仍得到0x089abc0e。
“有循环上限”不等于“调用者能判断这次查询成功”。

### 可复用的位运算与需要修正的状态处理

下表记录原软件公式，单位仍未确认；r表示对应读数。每个函数原地址/代码哈希也在契约中。

| 原方法 | 已验证输入和结果 |
|---|---|
| get_sa_perf_status / get_sa_pll_status | 相对0x5918 / 0x5848的完整64位读取 |
| get_ipu_ratio | `(r64 >> 27) & 255`，不能先截为32位 |
| get_sav_vid | 低8位为0则返回0；否则`((r&255)+((r>>9)&255)) * (bit8 ? 10 : 5)` |
| get_memss_qclk_ratio / get_geardown | 相对0x12908低8位 / 相对0xe088的bit0 |
| get_dll_bw_cb | 相对0x2804；三个输出分别为`(r>>23)&15`、`(r>>27)&3`、`(r>>21)&3` |
| bandgap_bypass | 默认绝对地址0xfe001f64的bit1；原代码会临时改写共享RW_MMIO基址 |

bandgap_bypass返回后恢复原基址；原邮箱不完成时则停在基址已变为0xfe000000的状态。
这里只观察单线程停滞点，没有声称已经执行真实并发竞争。新实现应直接传完整地址，避免临时修改共享地址状态。

GetLvrTarget的四对常量为[1,1]、[4,5]、[3,5]、[2,5]，构造默认scale=800。
先算`base=(u64(scale)*u32(raw)+256)>>9`，再算`(base*denominator+numerator/2)/numerator`，均为整数运算。
直接调用者的rail索引在原函数中无边界检查；本组只执行合法0–3，包含raw=0xffffffff以验证64位中间值。
例如raw=511、rail=3返回1995，不能把这个数自行标注为mV。

get_fused_uncore_voltage读取0x40b0/0x40b4，每个拆出3个9位字段，返回六个转换值，
并清空调用者selected向量后写入两项。选择器分段点为3200/6400/9600；段间在原始字段上插值，
最后`u32((raw+256)*scale)>>9`。减法和乘法均有32位无符号回绕。
输入[511,200,0,400,100,0]、selector=3201时，六个端点均小于1200，selected却为[2098350,2098176]。
这是原指令反例，移植应明确处理降序/溢出，不能把异常大值当成新硬件规格。

get_lvr_rails按顺序读取0x4148、0x4158、0x4110、0x4610、0xa030、0x4930、0x4100、0x492c、0x4928、0x4890。
全部取低9位raw；通常rail取bit10–11、flag取bit12，只有0xa030改取bit9–10和bit21。
返回十个GetLvrTarget值，并向传入vector<bool>追加十个标志，**不会清空旧标志**。
32项逐位实验和63/64位容量边界、重复调用均复现这一行为；未来刷新应定义一次快照的容器所有权。

### 验证及接续入口

[639项报告](validation/legacy-nvl-components-windows.json)为623项返回、7项范围异常边界、9项预期预算停止；
不是639次硬件成功。[19项回归](../analysis/tests/test_nvl_components.py)固定错误/宽度/地址/增长反例，
并从原构造器重新生成契约后逐字节比较。fixture还包含未运行的异常落地块，不把字节数等同于路径覆盖。
本地全套结果见[本阶段验证](validation/legacy-nvl-components-local.json)。新CI步骤也会重新导出契约并比较，但尚无新云端结果。

```sh
PYTHONPATH="$PWD/build/reference-tools" python3 analysis/tools/legacy-nvl-components.py \
  --output build/nvl-components.json --export-contract build/nvl-components-contract.json
cmp analysis/contracts/nvl-components.json build/nvl-components-contract.json
```

另有[refresh静态依赖清单](validation/legacy-nvl-refresh-static.json)：0x5fb110、17813字节，
602个直接CALL位置、27个直接目标，该函数体内没有间接CALL指令。此计数未递归进Qt、信号和被调函数，
不代表不存在间接业务，也不意味着refresh已执行或完整恢复。
可复现为`elf-runtime-audit.py 原ELF --functions '^_ZN10intel_ctl67refreshEv$' --instructions --output 原始报告.json`，
再按清单reproduction字段从selected_functions按target归并kind=call项。
ratio/UFS、逐核电压/频率、NGU、9595及Qt显示依赖已按原CALL保存，便于下一阶段按字段追踪。

后续功能恢复的接口、实现顺序和验收条件见[平台恢复资料](platform-recovery.md#离线研究形成的功能恢复资料2026-10-09)。
作者现已明确移植指Ubuntu22.04到其他系统，当前优先顺序见[跨发行版迁移](multi-distro.md)，不以本节算法恢复为前置条件。
大配置前段和栈收尾、时序显示消费者、refresh/Qt、剩余核心表消费者和其他平台面板继续保持未完成状态。
原ELF、生产GUI/HAL/内核及96字节ABI未改；本阶段修正的是提取器，旧硬件算法缺陷尚未接入新实现修复。

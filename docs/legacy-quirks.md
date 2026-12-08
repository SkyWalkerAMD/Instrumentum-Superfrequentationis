# R1–R4 原版行为与真机安全模式建议

本索引以六平台收口基线 `506235e` 为准。R4 的 12 条轨道有 29 个 `legacy_quirk` 源码见证项，Curve Shaper 专项另有 1 项。其中两块 TR5 的 FD 选页拒绝共用同一段指令，下表合列。R1–R3 已复现的相关行为附在对应平台下。右栏是未来真机模式的设计建议，本轮验收使用模拟后端。[逐轨道见证、原件 SHA-256 和样本](validation/r4-evidence-audit.json) · [原版面板与复验入口](original-board-panels.md)

未标模块的地址是 OCTool Linux ELF RVA（最低加载地址为零）。Windows 地址标为 PE RVA。8051、SMU 和 MP5 使用各自固件镜像的代码地址，DXE 使用模块 RVA。

## W790

| 标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|
| `mixed_ehv_loadline_page` | `vrm1528::wr_ll2`，`0x3b8610`。EHV 的 `0x28` 写先选页 1，再选页 0，最终改变 FAON。EHV 的 `0x46` 写只选页 1。 | 分别显示请求页、实际页与两路回读。无法确认目标页时阻止写入。[R3 负载线](validation/r3-w790-bc-panel.json) · [R4 OCP](validation/r4-w790-a-rea.json) |
| `w790_ocp_rejected_select_uses_prior_page` | `vrm1528::rd_ocp1/2`（`0x3b86c0/0x3b8710`）、`wr_ocp1/2`（`0x3b8760/0x3b87d0`）在选页被拒后继续在旧页读写。 | 对选页单独确认，失败即终止该路操作并使旧回读失效。[32 个拒选页组合](validation/r4-w790-adversarial.json) |
| `nonempty_invalid_edit_writes_zero` | 第二枚 Apply，`w790_mb::on_pushButton_2_clicked`（`0xa2da80`）。非空但转换失败的 OCP 文本仍发出零值写入，空框跳过。 | 检查转换成功标志和范围，明确区分空框与数字 0。[按钮和 Qt 转换回放](validation/r4-w790-a-rea.json) |
| `applied_after_discard` | 同一槽 `0xa2da80` 在丢弃一个或两个写字后仍提示 `Applied!`，然后刷新。 | 保留两路独立接收状态，完成回读后显示匹配、拒绝或未知。[按钮与拒写](validation/r4-w790-a-rea.json) |
| `word_ready_on_poll_51_reissues` | `Rd_ECSMB_Word` / `Wr_ECSMB_Word`（`0x3a4250/0x3a4900`）在第 51 次轮询才就绪时重发整个请求。 | 限定重试次数，写入前检查前次事务是否已生效。[字事务回放](validation/r4-w790-a-rea.json) |
| `word_timeout_uses_return_registers` | 同一对函数连续 52 次忙后，读仍取 EC 寄存器 4、5，写路径直接返回。 | 超时后标为未确认，保留原始字节作诊断，随后独立读取。[字事务回放](validation/r4-w790-a-rea.json) |
| `w790_rail_unchecked_qt_input` | 第一枚 Apply，`w790_mb::on_pushButton_clicked`（ELF `0xa2d180`，PE `0xd5b490`）。三路电压的非空非法文本按输入零计算偏移。 | 逐个验证输入、单位和板级有效范围。[两版按钮回放](validation/r4-w790-b-rea.json) |
| `w790_rail_offset_byte_wrap` | 同一槽。Linux 的有符号比较和低字节截断使正向 128 个步长编码为 `0x80`，回读显示基线。Windows 在 PE `0xd5b597` 设置上限 1800。 | 用宽整数检查有效步数和往返编码，越界时显示板型与输入版本。[两版边界](validation/r4-w790-b-rea.json) |
| `w790_rail_applied_after_refusal` | 第一枚 Apply（ELF `0xa2d180`，PE `0xd5b490`）遇到空框、部分或全部拒写仍先提示，再读回三路旧值或新值。 | 按电源轨分别报告是否请求、是否接受和实际回读。[掩码回放](validation/r4-w790-b-rea.json) |
| `w790_rail_ec_byte_timeout` | `Rd_ECSMB_Byte` / `Wr_ECSMB_Byte`（`0x3a4180/0x3a4770`）。计数 50 时就绪会重发。耗尽 52 次采样后，读仍取寄存器 4，写无完成结果。 | 读数附完成标志，超时写单独复核。[字节事务回放](validation/r4-w790-b-rea.json) |

## W890

| 标记或证据描述 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|
| MC_VDD0 的温度槽复用于 DVID（`temperature slot 4`） | `w890_vrm_module::refresh`（`0xa479d0`），取数点 `0xa48362/0xa4839c`。MC0 从温度槽 4 取上下斜率，忽略自身槽 5。MC1 使用自身槽 5。R2 的 FAON/FIVRA 及 R3 的 EHV 也有逐行索引证据。 | 同时标出原始索引与原版显示源，取得各行独立寄存器证据后再启用编辑。[MC0/1](validation/r4-w890-a-rea.json) · [双行](validation/w890-dual-refresh.json) · [EHV](validation/r3-w890-78e.json) |
| MC 短回复丢失两行与 EC 恢复写（`short EC reply`） | `vrm1929::return_gamer_values_both`（`0x3d4070`）。短块在索引 3 异常，早于结尾的 EC 恢复和两行 Qt setter。 | 校验每块长度，在有证据的恢复路径中释放 EC 状态，将本次两行标为无效。[短块与异常指令](validation/r4-w890-a-rea.json) |
| `w890_probe_uses_status_after_unchecked_writes` | `is_device_ecsmb`（`0x3a3cb0`，判定 `0x3a3d20`）忽略四笔写的结果，末次状态低五位为零即可报告存在。 | 同时验证请求完成和设备身份。缺少确认时保持该路只读。[探测与拒写](validation/r4-w890-b-rea.json) |
| `w890_b4_probe_also_routes_b0` | `w890_mb` 构造器（`0xa3ea90`，分支 `0xa3ebc6`）。B4 探测成功会同时改用 B0、B4，未单独探测 B0。独立 VRM 窗口持有自己的目标对象。 | 每个替代地址分别验证，主板和独立面板分别保存身份与路由。[构造器](validation/r4-w890-b-rea.json) · [跨板验证](validation/r4-boundary-w790-w890.json) |

## WRX90E 与 TRX50

| 平台及标记或证据描述 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|
| WRX90E，TMC 固定标签 `2400` | `tr5_mb2::on_pushButton_clicked`（`0x9ce3e0`）和 `refresh`（`0x9cd670`）。高低字节可分别被拒。提示仍为 `Applied!`，标签仍为 2400。1405 固件的排队值、活动值和 EC 网格可能不同。 | 单独展示写入、网格、排队与活动原始值。物理比例待验证。[R3 独立网格](validation/r3-wrx90-tmc.json) · [1405 消费者](validation/r4-wrx90-a-rea.json) |
| WRX90E，`wrx90e_tmc_equal_active_keeps_pending_target` | MBEC-X690-0139 的 8051 槽 5 处理（`0xa722`，分支 `0xa776`）。新请求等于活动字时直接返回，先前排队的另一个目标继续等待服务。 | 将活动目标与排队目标分别复核，两者一致后再确认最终状态。[固件指令与边界](validation/r4-wrx90-a-rea.json) |
| 两板，探测只看低五位（`low five bits`） | `is_device_ecsmb`（`0x3a3cb0`，`0x3a3d25`）接受返回值零，即使完成位未置位。缺少返回字节则停在等待。 | 区分零、缺字节和已确认完成。进入设置之前确认硬件身份。[两次探测](validation/r4-wrx90-b-rea.json) |
| 两板，FD 选页被拒、步长字未核实（`Rejected page`、`rejected selector`） | `set_cg_fd1_stepsize`（`0x3a50a0`）。选页或后续字写被拒仍继续，C0/C2 可能落在旧页，构造器没有步长写后回读。 | 逐步确认页和两笔结果，保留部分成功，独立核实实际步长。[WRX90E 构造器](validation/r4-wrx90-b-rea.json) · [TRX50 回放](validation/r4-trx50-a-rea.json) |
| 两板，隐藏 CLK0 仍刷新（`hidden CLK0`） | `tr5_mb2` 构造器 / `refresh`（`0x9ce260/0x9cd670`）。D2 探测失败后隐藏 CLK0，仍运行 FD0 读取并更新隐藏编辑框。 | 将通道可见性与上次成功读取分别记录，探测失败的通道停止实时访问。[R1 双时钟](validation/six-wrx90e.json) · [R4 刷新](validation/r4-trx50-a-rea.json) |
| 两板，时钟输入未进入两枚 Apply（`typed CLK`） | `tr5_mb2::on_pushButton_clicked` / `on_pushButton_2_clicked`（`0x9ce3e0/0x9cf6d0`）均忽略输入的 CLK1/CLK0，提示后刷新时钟。 | 在存在可验证的板型专属设置入口前，将两个时钟显示为只读。[菜单、两个槽与回读](validation/r4-trx50-a-rea.json) |
| 两板，C0 完成位未置仍取返回字（`51 unsuccessful`） | `Rd_ECSMB_Word`（`0x3a4250`，轮询 `0x3a42c0..0x3a42f0`）。延迟计数 50 就绪会重发，计数 51 后仍忙也转入读数据。EC 数据端口自身仍可能等待。 | 分开记录 SMBus 完成与 EC 字节到达，超时不发布已确认步长。[轮询与等待反例](validation/r4-trx50-adversarial.json) |
| 两板，`tr5_second_apply_unconditional_notice` | `tr5_mb2::on_pushButton_2_clicked`（`0x9cf6d0`）。空框、拒写和部分成功均先显示 `Applied!`，再从 `0x9cf914` 进入整页刷新。 | 以两路实际回读判定，标明刷新中断之前已更新的字段。[R1 负载线](validation/six-trx50.json) · [R4 全页与等待](validation/r4-trx50-b-rea.json) |

早轮另有两组可见反例。第一枚 Apply（`0x9ce3e0`）在 Enable 写被拒时仍先提示，复选框要等到实际读取 `5d.bit3` 才更新。相同槽内 Vcore0 与 VSOC 会抑制相应的偏移框，非空非法文本仍参与转换。输入 Core0 Offset −35，刷新（`0x9cd670`）可将 `0xfff9` 按无符号数显示为 327645。未来安全模式宜分别报告已跳过字段、带符号的原始偏移与最后一次确认的 Enable 状态。[Enable 事务](validation/tr5-first-enable.json) · [12 个编辑框](validation/tr5-first-apply-fields.json)

## Z790

| 标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|
| `null_mapping_streams_zero` | `intel_memtime::timings_adl`（`0x8aa9e0`）经 `Read_MMIO`（`0x36ef70`）读非 kmod 空映射，将零送入格式器，外观与成功读取的零相同。 | 分列访问状态、原始字、缓冲值及最终显示。[相邻四行](validation/r4-z790-a-rea.json) |
| `unbounded_completion_poll` | kmod 的轮询谓词（`0x36e150`）要求完整 64 位字等于 1，循环自身无截止时间。捕获结束可以发生在完成之前或完成但缺少返回字时。 | 对观察设置截止时间，保留最后状态、已到达行和缺失字。[R3 tPPD](validation/r3-z790-kmod-tppd.json) · [R4 等待反例](validation/r4-z790-adversarial.json) |
| `z790_adl_settext_restores_only_vertical_scroll` | `timings_adl` 在 `0x8afcb3/0x8afcca` 读取两向滚动位置，`0x8afce4` 一次性设文本，`0x8afcfb` 只显式恢复垂直位置。 | 标出缓冲与已发布的区别。实时视图可独立保存两向滚动位置。[页尾三次回放](validation/r4-z790-adversarial.json) |
| `z790_adl_mailbox_unconfirmed_value_printed` | ADL Times 的 `timings_adl3` / `getval_frommem2`（`0x3043b0/0x23b000`）。101 次忙或非零完成码仍可格式化末次载荷，两次索引 7 各取各自的回复。 | 把显示值与完成状态并列，禁止用未确认值作为后续设置依据。[R1 邮箱](validation/six-z790.json) · [R4 主时序](validation/r4-z790-b-rea.json) |

## X870E

下列地址对应 ASUS ProArt X870E-CREATOR WIFI BIOS 2503、SMU 98.84.0。

| 标记 | 固件函数与行为 | 未来真机安全模式建议 |
|---|---|---|
| `granite_mp5_target_row4_retains_disabled_sensor` | MP5 在 `0x2c187` 按传感器使能跳过写入，逐目标 PM 第 4 行仍在 `0x2f4b0/0x2f4fd` 读取并累加先前值。 | 记录采样使能和新鲜度，保留字不能证明当前测量。[逐行来源与累加](validation/r4-x870e-a-rea.json) |
| `x870e_apob_descriptor_size_ignored` | 两个 DXE 提供者的记录选择器（模块 RVA `0x2bb0/0x2b20`）取首枚匹配 GUID 描述符，未用其声明长度约束独立 APOB 容器。 | 以实际捕获长度检查边界，报告声明长度与差异，保持描述符物理指针不解引用。[双提供者回放](validation/r4-x870e-b-rea.json) |
| `x870e_curve_shaper_forwarded_signed_byte_wrap` | SMU 转发表（镜像 PC `0x2ab74`）和 MP5 接收端（`0x2a048/0x2a073`）间传递求和结果的低八位并作符号扩展。不同输入甚至不同模拟实例可得到相同 15 项接收表。 | 并列显示宽整数的和、发送字节及接收结果。缺少采集时序时维持 `same_boot_verified=false`。[回绕与跨实例反例](validation/r4-x870e-shaper-boundary.json) |

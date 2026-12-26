# R1–R7 原版行为与真机安全模式建议

[R7 原版行为与平台计数](#r7-原版行为) · [R7 写入风险](validation/r7-write-hazards.json)

前六平台表记录截至 `506235e` 的 R1–R4 行为。R4 的 12 条轨道有 29 个 `legacy_quirk` 源码见证项，Curve Shaper 专项另有 1 项。其中两块 TR5 的 FD 选页拒绝共用同一段指令，下表合列。R5 从 `33c1619` 继续，R6 从 `a21e034` 继续。两轮新增见证按窗口和固件地址分别列出。右栏供未来真机模式设计，现有回放均使用模拟输入。[R4 审计](validation/r4-evidence-audit.json) · [R5 审计](validation/r5-evidence-audit.json) · [R6 审计](validation/r6-evidence-audit.json) · [原版面板与复验入口](original-board-panels.md)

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

## R5 新增见证

### W790

| 标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|
| `w790_pe_ocp_read_reuses_ec_bank` | Windows `Rd_ECSMB_Word`（PE `0x28df20`）整笔只选一次 EC bank，Linux（`0x3a4250`）在各寄存器访问前重选。模拟在低、高字节之间切到 bank 7，同一输入使 VCore 标签分别显示 2868 和 564。 | 将选 bank 与两次读取置于同一受控访问区间，无法保证一致时保留字节来源。[双版原字节与窗口回放](validation/r5-w790-a-rea.json) |
| `w790_faon_f2_and_word_can_land_on_different_pages` | `w790_mb` 第二枚 Apply（`0xa2da80`）通过 `0x3c49d3/0x3c4ae8` 两次选页。初始页 1 且只拒绝第一次选页时，FAON 的 F2 块改写页 1，接下来的 `0x28` 字改写页 0。页 1 的短回复还能在写字和恢复 EC 前中止。 | 逐段记录实际页与成功的部分，读回两页后再报告四项设置的结果。[选页、短块与拒写](validation/r5-w790-b-rea.json) |
| `w790_fivra_loadline_word_writes_page_zero` | 同一按钮在前一台 `0xbe` 控制器写 FIVRA 负载线时，先选页 1 读改 F2，再显式选页 0 写 `0x28`（ELF `0x3c4676/0x3c4788/0x3c479a`，PE `0x447139/0x447222/0x447231`）。即使全部写入均被接受，第二个字仍可能覆盖刚写入页 0 的 VCore。该控制器与 `0xbc` 的 EHV 各有独立页状态。 | 分别读回两个控制器的两页，并比对 F2 和 `0x28` 的实际落点。[八框联合回放](validation/r5-w790-adversarial.json) |

### W890

| 标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|
| `w890_mc_apply_writes_base_0x80_refreshes_0xac` | 两枚 MC 按钮（`0xa4bb00/0xa4c3a0`）调用 `vrm192c` 写函数，经对象 `+0x08` 向 `0x80` 选页和写入。窗口随后经派生对象 `+0x20a` 从 `0xac` 刷新。 | 将请求与回读的目标地址分别呈现，验证同一目标的回读后再确认。[MC 两页写入与读回](validation/r5-w890-a-rea.json) |
| `w890_mc_apply_negative_combo_serializes_ffff` | 两行的 IOut/Temp 写函数（页 0 入口 `0x3c6eb0/0x3c6c50`）只封顶，空选择的索引 −1 转成 `0xffff`。DVID 两个索引各自取低四位，两项都为 −1 时数据字节为 `0xff`。 | 编辑未作有效选择时跳过对应事务，并显示原始寄存器值。[负索引与逐笔负载](validation/r5-w890-a-rea.json) |
| `w890_mc_apply_notice_precedes_unconfirmed_refresh` | 两枚 MC 按钮显示 `Write / Applied!` 后才进入 `refresh`（`0xa479d0`）。全部拒写也能显示提示，随后 MC 短块可阻断两行更新与 EC 恢复。 | 以各项接收与刷新完成状态分别报告，保留旧标签的采样时间。[独立拒写与短块](validation/r5-w890-a-rea.json) |
| `w890_vrm1929_ocp2_retains_high_nibble` | `vrm1929::rd_ocp2`（`0x3aed4b`）返回页 1 的完整 16 位，页 0 的 `rd_ocp1` 在 `0x3af220` 取低 12 位。同一字 `0xf123` 分别显示 61731 与 291。 | 同时显示原始字、页和显示位宽，等待板型证据确认高位的解释。[两页读数](validation/r5-w890-b-rea.json) |
| `w890_dialog_vmin_uses_base_address_80` | 独立 VRM 窗口的 FAON、FIVRA、EHV 三枚 VMin 按钮经 `0x3adca8/0x3addc8` 向基类地址 `0x80` 写 `0x2b`，独立刷新分别读 A4、A4、A8。与同表 MC 的双地址现象共用基类机制，这三枚按钮具有各自的目标及页。 | 分别记录所操作窗口、基类写目标及派生读目标，校验控制器身份。[三枚 VMin 按钮](validation/r5-w890-b-rea.json) |
| `w890_b0_voltage_request_ignores_refused_page` | 主板刷新在 `0xa3e192` 调 `vrm1929::rd_vcore2`（`0x3cc0e0`）。B4 探测通过后，B0 的页 1 选择遭拒，后续 `0xcd` 四字节电压请求仍发往当前页。缺回复时四个 OCP 标签保留旧值，已经发出的 Apply 通知仍在。 | 为电压请求保留实际页和回复状态，页失配时停止解释后续 OCP 标签。[B0 电压请求与窗口对抗](validation/r5-w890-adversarial.json) |

### WRX90E 与 TRX50

| 平台与标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|
| WRX90E `wrx90e_tmc_timer0_pending_bit_coalesces` | 1405 MBEC 的 8051 ISR（`0xdae6`）对 `F900.bit1` 作 OR，分派器（`0xb0b8`）清除此位后处理事件。此前的多个中断可合并。只有 `FE84` 的阶段 1、3 经 `0xdf3c` 调用 `0x2033`。 | 用分派序列记录进度。Timer0 重载后的 2,501 个计数只能在输入时钟已知时换算时间。[原中断、分派与相位](validation/r5-wrx90-a-rea.json) |
| WRX90E `wrx90e_tmc_init_equal_active_retains_request` | 1405 的运行初始化 `0xa661` 设置槽 5 默认 336。若活动字已为 336，`0xa776` 直接返回，旧请求镜像仍可为 `0x1234`。同一返回分支在 R4 已证实会保留待处理目标，本项记录初始化入口的后果。 | 分别读取活动字、请求镜像及待处理位。仅凭初始化或默认活动值不能确认队列状态。[初始化与宿主到槽 5 的回放](validation/r5-wrx90-a-rea.json) |
| 两板 `tr5_enable_input_buffer_wait_has_no_deadline` | `tr5_mb2` 的 Enable 写入每个寄存器前经历六处输入缓冲等待。ELF `0xa7d8b0` 和 PE `0x4d75e0` 在忙位持续置位时停在当处，较早完成的寄存器写入保留，通知尚未出现。 | 保留最后到达的端口阶段和已完成的寄存器，给等待设置时限。[独立忙位与部分写入](validation/r5-wrx90-b-rea.json) |
| Windows 两板 `tr5_windows_clock_button_blank_clk1_reaches_setter` | `tr5_mb2::on_pushButton_7_clicked`（PE `0xce5a30`）允许空或转换失败的 CLK1 以零进入设置函数。CLK0 有单独的非空门。Linux 同一元对象槽号进入 `closeEvent`。 | 对每一路分别校验转换和可编辑状态，显示设置后独立返回的时钟。[Windows Apply BCLK 与 Linux 槽位](validation/r5-wrx90-b-rea.json) |
| TR5 备用窗口 `tr5_manual_clock_scratch_ignores_fd_refusal` | `tr5_mb` 的设置槽（ELF `0x9c6140`，PE `0xce09a0`）在外部时钟写被拒后仍按 Scratch 签名和 strap 条件更新 Scratch。 | 分开核对设备与 Scratch，记录各笔接受状态。[两种原窗口构建](validation/r5-trx50-a-rea.json) |
| TR5 备用窗口 `tr5_manual_internal_refresh_reads_external` | 内部模式的 Apply 经 `0x233030` 更新 FCH。另一次独立 `refresh`（`0x9c63d0`）仍读外部 FD1、FD0，更新两个文本，包括隐藏的 CLK0。 | 把设置源和显示读数源同时展示，按实际路由确认结果。[内部写与外部回读](validation/r5-trx50-a-rea.json) |
| TR5 备用窗口 `tr5_manual_fd1_read_uses_fd0_fraction` | `rd_cg_bclk_fd1`（`0x3a52b0`）和 FD0（`0x3a51e0`）都取 E7…E4 的分数。FD1 写包从 F0 开始。在按字节存储的模拟设备上，FD0 的分数会改变随后显示的 CLK1。 | 保存各通道读写的实际寄存器，板级时钟器件的寄存器别名需独立核实。[写包与两路读包](validation/r5-trx50-a-rea.json) |
| TR5 备用窗口 `tr5_manual_out_of_range_divider_abi_rounding` | 外部时钟写函数（ELF `0x3a5a40/0x3a5d70`，PE `0x28f620/0x28f3d0`）用不同精度计算越界除数的分数。输入 `6.25e-7`，ELF 写包为 `0000000000feffff`，PE 为全零。在同一字节设备模型上分别显示 625 与 `inf`。 | 检查除数是否可表示、回读是否有限，再提交设置。[双版极值回放](validation/r5-trx50-a-rea.json) |
| TR5 备用窗口 `tr5_manual_scratch_value_overwrites_tag` | `tr5_mb` 手动设置（ELF `0x9c6140`，PE `0xce09a0`）将输入乘 100 后与签名作 OR，未先截成低 16 位。`2622.5` 使 Scratch0/1 变为 `0x4d47006a/0x4247006a`，后续签名测试将失败。 | 写前检查数值位宽，写后同时复核签名与值。[两组 Scratch 标识](validation/r5-trx50-a-rea.json) |
| 两板 `tr5_loadline_restore_forces_ec_mode_two` | `tr5_mb2` 的第二枚 Apply 经 `stopec/startec`（`0x3acd20/0x3acd70`）依次写 EC bank 4、reg 0 为 0 和 2。初值为 `0xa5` 时也恢复为 2。设备已接收负载线字后等待状态时，仍可停在 0。 | 记录进入前的 EC 模式和各通道已发出的命令，复核恢复结果。[前后模式与六个等待点](validation/r5-trx50-b-rea.json) |

### Z790

| 标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|
| `z790_tvb_voltage_opt_also_writes_vmax` | `intel_ctl::on_pushButton_4_clicked`（`0x851f80`）选项 17 的分支 `0x852470` 先提交 bit 3，再独立提交 Vmax 的 bit 4。选项 18 只操作 bit 4。 | 在写入前列出两个实际改变项，分别确认。[两条完整按钮分支](validation/r5-z790-b-rea.json) |
| `z790_tvb_second_read_overrides_ready_word` | 两个设置器（`0x37fe50/0x37ff10`）在首次查到 ready 后另读一次，最终修改这笔低字。额外一读即使又忙或报错，也可用来构造 SET。 | 记录两次原始回复，仅使用状态已确认的操作数。[独立查询与操作数](validation/r5-z790-b-rea.json) |
| `z790_tvb_rejected_set_still_reports_applied` | `0x37feea/0x37ffaa` 发出 SET 后返回，槽在 `0x8522c3` 路径显示 `Applied!`。拒绝其中任一笔仍可看到提示。 | 对每笔 SET 单独标出接收/拒绝/未知，并安排独立读回。[拒写掩码](validation/r5-z790-b-rea.json) |
| `z790_tvb_invalid_text_clears_disable_bits` | `0x851ffd/0x852028` 的原 Qt 无符号转换令非空的 `1x` 或 `4294967296` 生成零，选项 17 可清除两个 disable 位。 | 显式检查 Qt 的转换成功标志，越界或非法时保留旧值。[原字符串转换](validation/r5-z790-b-rea.json) |
| `z790_tvb_report_formats_unconfirmed_word` | 独立报告 `intel_report::refresh` 经 `Rd_Misc_Ratio`（`0x395240`）取回复，未依据高字的 busy/error 分支就格式化低字的位 1…4。 | 将报告采样的状态与显示位分开，保留缺少返回字时的不确定状态。[独立报告场景](validation/r5-z790-b-rea.json) |
| `z790_tvb_report_vmax_sress_label` | 同一报告 `0x32857f/0x3285a8` 的 Vmax 标题原文拼作 `TVB VMax Sress Disabled`。 | 可保留原文作诊断映射，界面同时提供明确的字段含义。[报告字面与指令](validation/r5-z790-b-rea.json) |

### X870E

| 标记 | 固件函数与行为 | 未来真机安全模式建议 |
|---|---|---|
| `granite_mp5_target_row8_retains_gated_counter` | 2503 MP5 行 8 的生产者（`0x2cae8`）关闭或经过计数为零时保留旧计数与源 `0x12888`。PM 采样仍使用当次 `0x1302c` 系数累计，存在的目标继续按紧凑序号输出。 | 分开记录采样门、计数是否推进与乘数，给沿用的值标记上一次来源。[双固件生产与导出](validation/r5-x870e-a-rea.json) |
| `x870e_mp5_shaper_commit_ignores_tier_history` | MP5 接收器在 `0x2a052` 测提交位，置位便在 `0x2a055/0x2a058` 调用两次重建。原序列中的五档未全部写入时也能触发。同一 60 字节表可来自不同发送历史。 | 除逐点吻合程度外，独立保留发送时序。只比较离线文件时维持 `same_boot_verified=false`、`mp5_commit_verified=false`。[逐存储快照与六个提交时点](validation/r5-x870e-b-rea.json) |

## R6 新增见证

R6 从 `a21e034` 接续，新增 35 个独立标记，并复现 17 个已有标记。下表给出每个新增标记的原件、入口和可复验输入。两条 TR5 轨道观察到的固定负载线地址共用同一个标记。最后一栏供未来真机模式设计。[逐轨证据审计](validation/r6-evidence-audit.json) · [六平台复验与计数](validation/r6-platform-summary.md)

### WRX90E

| 平台 | 标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|---|
| WRX90E 1405 MBEC | `wrx90e_tmc_index24_cached_without_acceptance` | 银行 7 的 `CODE 0x5c20` 在索引 `0x24` 下经 `0x5cb5` 调公共函数 `0xa722`。输入越界时，槽 5 的请求字和活动字保留原值，第 2 页仍从 `F84A:F84B` 读回本次输入并报告成功。 | 记录第 2 页缓存、第 3 页请求、活动字与待处理位，区分回显、排队和生效。[正常宿主路径与调度](validation/r6-wrx90-a-rea.json) |
| WRX90E 1405 MBEC | `wrx90e_tmc_timer_borrow_leaves_counter` | `CODE 0xd01d` 借用 Timer0，用 `0xd047` 等待 TF0。返回时恢复 TCON、TMOD、IE，计数器仍在借用后的值，`SFR 0x86.bit1` 保持置位。该函数的正常运行调用者仍待证。 | 转换实际时间前须确认调用者、时钟源、分频和剩余计数，保留原始计数。[寄存器回放](validation/r6-wrx90-a-rea.json) · [独立 8051 解码](validation/r6-wrx90-sleigh.json) |
| Windows TR5 主窗口 | `tr5_mb2_fch_clk1_read_mixes_samples` | `tr5_mb2` 的 CLK1 读取器（PE `0x1e2db0`）在 `0x1e2de1` 和 `0x1e2e12` 分别读同一 FCH 字，分次取整数索引和分数。两次之间改变字即可生成混合读数。 | 同时保留两份原始采样、各自的返回状态及采样顺序，必要时用一致的采样重新确认。[原 Windows 读取器](validation/r6-wrx90-b-rea.json) |
| Windows TR5 主窗口 | `tr5_mb2_fch_clk1_ignores_read_status` | PE `0x1e2db0` 在每次调用前清零输出字，返回后直接取位。错误状态带回的数据仍可参与换算。已返回且未写输出的调用会用零，尚未返回则保留旧显示。 | 区分失败返回、缺少输出与回调仍在等待，并保留旧标签的来源。[回调与窗口发布](validation/r6-wrx90-b-rea.json) |

### W790

| 平台 | 标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|---|
| W790 独立 VRM 窗口 | `w790_dialog_negative_loadline_wraps_to_u16` | `w790_vrm_module` 四个按钮调用的 Gamer LL 写函数（如 `0x3c5dc0`）对较大正值封顶，负值乘以 256/5 并截断到低 16 位。`-1` 可编码为 `0xffcd`。 | 显示请求值、编码字及解码值，按已确认的范围拒绝回绕输入。[ELF、PE 原按钮](validation/r6-w790-a-rea.json) |
| W790 独立 VRM 窗口 | `w790_dialog_bc_rows_display_be` | `w790_vrm_module::refresh`（`0xa34860`）先读取、发布 `0xbe` 的两行，再读取 `0xbc`。第二设备全部返回后，FAON、EHV 两行各七个控件却再次使用第一设备的值。 | 每行保留实际读设备和页，将原界面值与对应设备的原始回复分别显示。[四路独立输入](validation/r6-w790-a-rea.json) |
| W790 独立 VRM 窗口 | `w790_dialog_page0_dvid_uses_temp_word` | 同一刷新（`0xa34860`）在页 0 发布 DVID 上、下调索引时，从温度项的回字拆取两个半字节。页 1 使用斜率项的回字。 | 记录寄存器项目和两份原始块，显示每个下拉框实际采用的来源。[温度与 DVID 分离样本](validation/r6-w790-a-rea.json) |
| W790 独立 VRM 窗口 | `w790_dialog_unselected_scale_writes_ffff` | 四个行按钮（`0xa37160`、`0xa375c0`、`0xa37a10`、`0xa37e80`）将 IOut、Temp 控件无选项的 `-1` 作为 `0xffff` 写入 `0xcd` 块的项目 1、2。 | 要求两个下拉各有有效索引，记录实际发送的四字节。[负索引写入](validation/r6-w790-a-rea.json) |
| W790 主板 | `w790_mc_vccd_open_loop_steps_cross_target` | 首枚 Apply（ELF `0xa2d180`、PE `0xd5b490`）从首次 MC_VCCD 读数以 10 为步长递增或递减，直到达到或越过目标。随后各步沿已算值推进，即使中间拒写亦然。 | 显示每个步骤的接收状态与独立读回，显式处理目标不在步长格点的输入。[完整双版本按钮](validation/r6-w790-b-rea.json) |
| W790 主板 | `w790_mc_vccd_linux_signed_target_windows_clamps_1800` | 同一 Apply 的 Windows 路径（PE `0xd5b69c`）把无符号目标封顶为 1800，Linux 按有符号 32 位目标比较。从 1200 输入 1801，两版分别走到 1800 与 1810。 | 保留程序版本、原始文本、转换后的目标和计划步数，并检查板型范围。[输入边界](validation/r6-w790-b-rea.json) |
| W790 主板 | `w790_mc_vccd_below_base_wraps_encoded_word` | `vrm1310::wr_vcore`（ELF `0x3b98e0`、PE `0x44e640`）对从基数 1100 得到的负步数取低 10 位。模拟由 1100 向 1099 移动时先写 1090，原读函数随后显示 2370。 | 写前验算低十位与往返数值，回绕时中止。[编码与独立回字](validation/r6-w790-b-rea.json) |

### W890

| 平台 | 标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|---|
| W890 主板 | `w890_vcore2_short_block_skips_clear_and_ec_restore` | `vrm1929::rd_vcore2`（`0x3cc0e0`）收到少于 4 字节的返回向量时，在 `0x3cc3ef` 进入越界路径。随后清 `0xcd`、恢复 EC 和整窗发布均被跳过。 | 保留失败处的页、长度及 EC 状态，单独确认恢复结果后再采样。[短块与未返回对照](validation/r6-w890-a-rea.json) |
| W890 主板 | `w890_cd_block_ready_ignores_status_code` | `Rd_ECSMB_Block`（`0x3a55f0`）在 `0x3a56a1` 只按 ready 位决定退出。低位错误码可与 ready 并存，四个数据字节仍被读取。 | 同时报告状态码、ready 位和原始数据，并按协议检查错误码。[状态矩阵](validation/r6-w890-a-rea.json) |
| W890 主板 | `w890_cd_block_ready_on_poll_51_reissues` | 同一块读取器在第 51 个回复首次就绪时仍经过 `0x3a56a5` 的重发分支。 | 记录每次请求及就绪的轮询位置，核对重发后的回复与请求对应关系。[临界轮询与重发](validation/r6-w890-a-rea.json) |
| W890 主板 | `w890_cd_block_timeout_reads_four` | 块读取器 `0x3a55f0` 在 52 次均未就绪后仍到数据路径，依次访问 EC 数据寄存器 4 至 7。旧寄存器字节可组成完整电压字。 | 标出超时和各字节采集状态，禁止把状态未确认的返回发布为新采样。[超时后四次读取](validation/r6-w890-a-rea.json) |
| W890 独立 VRM 窗口 | `w890_faon_ehv_apply_alias_base_page_zero` | FAON、EHV 的两个按钮（`0xa4b240/0xa4b6a0`）对同一基类地址 `0x80` 页 0 写相同六个项目，连续 Apply 可互相覆盖。两条刷新路径各从 A4、A8 获取数据。 | 对每条操作核对写设备、写页和独立读回设备，并标出共享写目标。[连续两次 Apply](validation/r6-w890-b-rea.json) |
| W890 独立 VRM 窗口 | `w890_vcore_apply_uses_mode_probed_at_0x80` | VCore 按钮（`0xa4ade0`、PE `0xd6d280`）在 A0 上写 VMin/VMax，却使用构造时从 `0x80` 页 0 读到的 VOUT_MODE 指数。四个对象分四次取样并各自保留结果。同一输入 500 可写出 256 或 64。 | 记录四次探测各自的顺序和回复，确认本按钮使用的指数与实际写目标。[构造、原 writer 与换算](validation/r6-w890-b-rea.json) · [四次独立取样](validation/r6-w890-adversarial.json) |

### TRX50 与两板共用的 TR5 路径

| 平台 | 标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|---|
| TR5 备用窗口 | `tr5_fallback_loadline_uses_fixed_88_a0` | `tr5_mb::refresh`（`0x9c63d0`）和第二枚 Apply（`0x9c8480`）对部分负载线操作固定使用 `0x88/0xa0`。同一窗口的电压及 OCP 控制器可以分别探测回落到 `0x84/0x90`。 | 分项显示实际访问地址、探测地址及页，确认每类操作的设备身份。[原读取](validation/r6-trx50-a-rea.json) · [原八框 Apply](validation/r6-trx50-b-rea.json) |
| TR5 备用窗口 | `tr5_fallback_zero_offset_displays_out_of_range_vcore` | 从 `0x9c64b3` 进入的第一对读数中，offset 等于 0 时仍发布原换算的 Vcore，即使数值超出 751–2299 的检查范围。 | 对发布的电压独立作范围检查，保留 offset 原始值。[两控件反例](validation/r6-trx50-a-rea.json) |
| TR5 主窗口 | `tr5_loadline_refused_page_writes_old_page` | `tr5_mb2` 第二枚 Apply（`0x9cf6d0`）经 `vrm192c::wr_ll_tr5`（`0x3ad6f0`）选页遭拒仍写 `0x28`。原选择页 1 可因此被修改，随后的刷新重新选页 0 并显示该页旧字。 | 记录确认的选页、被写入的实际页及读回页，对每页分别核对。[写入后两页读回](validation/r6-trx50-a-rea.json) |
| TR5 备用窗口 | `tr5_fallback_ll2_reads_other_edit` | `tr5_mb::on_pushButton_2_clicked` 在 `0x9c888e` 检查 `lineEdit_15` 非空。缺少设备 `0x6c` 时，`0x9c88e2` 却从 `lineEdit_13` 取写入 `0xa0` 页 1 的数值。 | 提交前列出每路输入控件来源和实际目标，并对两个不同输入作独立回读。[单框与错框反例](validation/r6-trx50-b-rea.json) |
| TR5 备用窗口 | `tr5_fallback_amd_ocp_overflow_writes_zero` | `0x6c` 存在时，`lineEdit_11` 路径在 `0x9c8725` 将无符号值转为浮点，AMD 写函数 `0x235aa6` 再转为有符号 32 位并保留低 16 位。输入 `4294967295` 可写 0。 | 转换前校验目标寄存器范围，并比较两条控制器路径最终编码。[原 AMD 与 EC 编码](validation/r6-trx50-b-rea.json) |
| TR5 备用窗口 | `tr5_fallback_amd_status_recheck_reissues_transfer` | 普通 AMD SMBus 模式下，选页 `0x232c70` 和写字 `0x232ad0` 首次得到完成结果后立即再读状态。若第二次状态的位 4…1 已不等于 1，`0x232d81/0x232d8d` 或 `0x232c01/0x232c0d` 会重发。同一次 Apply 因此可多次提交相同传输。 | 保存两笔不同的原始状态字节与实际传输次数，先确认上一次写入是否生效，再决定能否重发。[普通 AMD 控制器状态与重发](validation/r6-trx50-adversarial.json) |

### Z790

| 平台 | 标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|---|
| Z790 内存时序 | `z790_adl_zqcs_label_ignores_dram_type` | `intel_memtime::timings_adl` 在 `0x8acd0f` 对 `E448[20:10]` 固定显示 `tZQCS`。原件回放中改变模拟的 DRAM 类型不改变标签，寄存器资料对 DDR5 的这个位域使用 tZQLAT 名称。 | 根据内存代际核实位域语义，保留原界面标题和原始值。[两种 DRAM 上下文](validation/r6-z790-a-rea.json) |
| Z790 内存时序 | `z790_adl_times_omits_three_stored_labels` | `intel_adl_memtime::timings_adl3`（`0x3043b0`）在四个目标中均输出 44 行并保存 44 个描述符，却只保存 41 个成员名称。缺项为 tRPab_ext、tPPD、trefsbrd。 | 将描述符与显示名称按独立身份核对，记录无对应名称的行。[四份完整原清单](validation/r6-z790-a-rea.json) |
| Z790 B7 | `z790_ratio_max_per_core_ignores_core_editor` | 原选择槽 `0x8478a0` 只在索引 5 显示第二编辑框。索引 6 的 Max Per Core Ratio 在 `0x852500` 隐藏并忽略该框，按拓扑逐核提交。 | 提交前显示所有实际目标核与目标值，核对选中行对应的动作。[两个选项和原槽](validation/r6-z790-b-rea.json) |
| Z790 B7 | `z790_ratio_override_precedes_core_bounds` | 索引 5 在 `0x8523a7` 先更改 override，再按向量检查核心序号。越界异常可在 override 已更改、倍频仍未写入时出现。 | 先检查两份拓扑向量和核心序号，再更改 override。异常时重新读取已有状态。[分阶段异常](validation/r6-z790-b-rea.json) |
| Z790 B7 | `z790_ratio_bad_core_text_converts_to_zero` | 索引 5 的 Core 框非空时经 `0x852390/0x8523a7` 启用 override。原 Qt 转换失败的文字、负数及溢出值可转换为序号 0。零长度输入走全局分支。 | 分别检查空值、转换成功标志和有效核心编号。[原文本转换和路由](validation/r6-z790-b-rea.json) |
| Z790 B7 | `z790_ratio_bulk_second_get_supplies_payload` | `wrratio_masked`（`0x37b620`）逐核发两次 `0x1c` GET，`0x37b93e` 等处使用第二次回复的高 24 位构造 `0x1d` SET，即使先前已收到不同的就绪字。 | 保留两个回复和完成码，验证参与 SET 的原字，再进行提交。[两次 GET 的独立回复](validation/r6-z790-b-rea.json) |
| Z790 B7 | `z790_ratio_bulk_rejected_or_empty_still_applied` | 索引 6 的循环返回后到 `0x8522c3` 显示 `Applied!`。拓扑为空或 SET 被拒仍可显示，索引 5 的正常完成路径则直接返回。 | 显示目标核计数、每核发出和接受状态，以及独立读回结果。[空拓扑和拒写](validation/r6-z790-b-rea.json) |
| Z790 Linux B7 | `z790_ratio_short_read_copies_stack_suffix` | `Rdmsr/RdmsrTx` 在 `0x36f83c/0x36f8ec` 读完后直接复制八个栈字节。系统调用出错或仅返回部分字节时，余下字节来源于旧栈内容。后续写入仍可显式置位 override。 | 确认传输长度，分别标明已返回、强制置位以及仍取决于旧栈的位。仅在输入给出了原始栈字节时重建缺失部分。[模拟系统调用边界](validation/r6-z790-b-rea.json) · [未确认位与强制位](validation/r6-z790-adversarial.json) |

### X870E

| 平台 | 标记 | 原版函数与行为 | 未来真机安全模式建议 |
|---|---|---|---|
| ProArt X870E 2503 SMU | `x870e_smu_restore_zero_offset_spins` | `0x3d940` 通过 `0x35384` 恢复活动目标。在 `0x353aa` 读到目录偏移零时，执行停在 `0x353c6` 自环。前一目标的 K 字可能已恢复，末尾的 `0x78` 还未发送。 | 按活动目标核对目录偏移、已恢复的字及末尾命令，设定等待截止，并保留部分完成状态。[两个目标的恢复序列](validation/r6-x870e-a-rea.json) |
| ProArt X870E 2503 MP5 | `x870e_mp5_short_fuse_prefix_uses_preceding_anchor` | 第二次重建 `0x29f9c` 调用 `0x297a0` 时，若有效熔丝对前缀只有 0 或 1 组，原插值按带符号下标 `n-2` 读各槽锚值数组起点之前的字。不同旧字能改变输出。 | 记录有效前缀和依赖的前置字，缺少前置字时保留模型输出的未知状态。[重建及旧字对照](validation/r6-x870e-a-rea.json) |
| ProArt X870E 2503 SMU | `granite_smu_common_294_zero_reply_hides_fallback` | `0x37db8` 状态 3 的成功回复若最高字节为零，`0x37f05` 路径使公共 PM 字 294 发布 `+0.0`，三个固件内部镜像却可按后备索引取到非零值。 | 分别保留公共字、回复字节、后备索引和内部镜像。跨文件保持各自的采样身份。[原 SMU 发布与回退](validation/r6-x870e-b-rea.json) |
| ProArt X870E 2503 MP5 | `x870e_mp5_temperature_selector_three_reads_reciprocal` | 第一次模型重建 `0x29b14` 接受两位温度选择器。模拟熔丝给出值 3 时，`0x29b74/0x29b77` 的索引越过三个温点，读取相邻 `0x19aec` 的温差倒数，并把它写进目标槽的温点字段。该值在实板上是否出现仍待证。 | 核对选择器范围和实际来源，保留索引 3 与相邻字的原始位型，并区分固件模型输入与板级采样。[选择器与邻接字反例](validation/r6-x870e-adversarial.json) |

## R7 原版行为

R7 复核了 49 项独立行为，其中 **35 项新增**（29 项显示或读回差异，6 项设置请求或控制器状态风险），**14 项此前已观察**（12 项显示或读回，2 项写入风险）。同一行为跨轨道、版本或主板出现时，只计一个总数。[逐项记录、原件坐标与报告散列](validation/r7-legacy-quirks.json) · [写入风险复核](validation/r7-write-hazards.json)

本次审阅覆盖 24 份平台原件报告、8 份通用原件报告、28 份模拟器报告、6 份平台清单，以及 12 份版本和状态报告。固定 ELF、PE 及固件的原指令观察与独立模拟分开记录。`display_only` 对应界面、文件提示、读回或遥测投影的差异。`write_hazard` 对应已观察到的设置请求差异或控制器协议状态变化。实板接受、落盘结果、电气后果与固件同时性均有独立的证据边界。

新增写入风险中，W890 的无效文本转为零值请求、Z790 的隐藏核心选择列为高风险。W790 的三种请求差异与 W890 的访问状态未恢复列为中风险。两项既有 TR5 风险中，使用另一编辑框数值为高风险，依平台版本选择控制器对象为中风险。分级只依据原软件发出的设置请求和可观察的协议状态。[独立复核与分级](validation/r7-write-hazards.json)

### 平台计数

| 平台 | 新增显示 | 新增写入 | 既有显示 | 既有写入 | 独立归属合计 | 含共用项的适用数 |
|---|---:|---:|---:|---:|---:|---:|
| WRX90E | 4 | 0 | 1 | 0 | 5 | 6 |
| W790 | 2 | 3 | 6 | 0 | 11 | 11 |
| W890 | 3 | 2 | 3 | 0 | 8 | 10 |
| TRX50 | 3 | 0 | 1 | 2 | 6 | 8 |
| Z790 | 8 | 1 | 0 | 0 | 9 | 9 |
| X870E | 4 | 0 | 1 | 0 | 5 | 5 |
| 通用窗口 | 5 | 0 | 0 | 0 | 5 | 5 |
| **全局去重** | **29** | **6** | **12** | **2** | **49** | — |

前五个数值列各项只归属一次。最后一列在每个有原件证据的平台各计一次，存在交叠。两块 TR5 对完整板名共用 `tr5_mb2` 主窗口，家族备用窗口另有路由。通用菜单与文件行为单列。

| 共用记录 | 适用平台 | 去重依据 |
|---|---|---|
| `tr5_windows_refresh_samples_only_nonempty_edits_after_first` | WRX90E、TRX50 | Windows TR5 后续刷新按编辑框内容决定是否取样。[wrx90-c-rea](validation/r7-wrx90-c-rea.json) · [trx50-d-rea](validation/r7-trx50-d-rea.json) |
| `tr5_named_offset_readouts_initially_say_tmc` | WRX90E、TRX50 | TR5 主窗口的四个偏移读数初值均为 TMC。[trx50-d-rea](validation/r7-trx50-d-rea.json) · [wrx90-c-sim](validation/r7-wrx90-c-sim.json) |
| `applied_after_discard` | W790、W890、TRX50 | Apply 通知与实际接收、独立回读分开。[w790-a-rea](validation/r7-w790-a-rea.json) · [w890-d-rea](validation/r7-w890-d-rea.json) |
| `w790_rail_ec_byte_timeout` | W790、W890 | 同一 EC 字节读取器在到期后仍可返回并显示数值。[w890-b-rea](validation/r7-w890-b-rea.json) · [global-ec-rea](validation/r7-global-ec-rea.json) |

### WRX90E 与 TR5 共用主窗口 的 R7 记录

| 标记、类别和历史 | 原程序中能观察到的结果 | 证据 |
|---|---|---|
| `rw_ecram_first_byte_seeds_value_once`<br>新增 `display_only` | 独立 EC 查看器把首次可用字节填入 Value Hex。Linux 等待其余字节时，旧网格与新编辑值可并存。以后切换银行也保留已有编辑值。 | [wrx90-b-rea](validation/r7-wrx90-b-rea.json) · [wrx90-b-sim](validation/r7-wrx90-b-sim.json) |
| `rw_ecram_windows_grid_can_mix_bank_captures`<br>新增 `display_only` | 后台逐字节覆盖同一缓冲区。窗口在两笔采样之间刷新，可在新选中的银行下显示新前缀及旧后缀，直至本轮读完整页。 | [wrx90-b-rea](validation/r7-wrx90-b-rea.json) · [wrx90-b-sim](validation/r7-wrx90-b-sim.json) |
| `rw_ecram_windows_reopen_keeps_reader_stopped`<br>新增 `display_only` | Windows 查看器共用进程内的读取标志。一次正常关闭后，重开时窗口和定时器仍启动，读取线程会在首轮采样前返回。另一扇已打开的窗口也可只剩刷新回调。 | [wrx90-d-rea](validation/r7-wrx90-d-rea.json) · [wrx90-d-sim](validation/r7-wrx90-d-sim.json) |
| `rw_ecram_linux_title_rw_ioport`<br>既有 `display_only` | 同一菜单在 Windows 打开标题为 RW ECRAM 的窗口。R3 已记录 Linux 菜单、窗口和网格的这组名称。 | [r3-wrx90-tmc](validation/r3-wrx90-tmc.json) · [wrx90-b-rea](validation/r7-wrx90-b-rea.json) |
| `tr5_windows_refresh_samples_only_nonempty_edits_after_first`<br>新增 `display_only` | 主窗口首次取齐 13 个字段。后续刷新只为有文本的字段采样，随后仍发布所有缓存值。清空编辑框后，对应标签可继续显示上一次的读数。 WRX90E 与 TRX50 的完整大写板名均进入 tr5_mb2。R6 已知首轮时钟门控，本条新证据覆盖后续各编辑框的取样条件。 | [wrx90-c-rea](validation/r7-wrx90-c-rea.json) · [trx50-d-rea](validation/r7-trx50-d-rea.json) |

### W790 的 R7 记录

| 标记、类别和历史 | 原程序中能观察到的结果 | 证据 |
|---|---|---|
| `w790_mb_numeric_caller_limits_differ_by_os`<br>新增 `write_hazard` | 四个编辑框中，Windows 在调用设置函数前按路限幅，Linux 将转换结果传给函数。相同文本可以形成不同的设置请求。A、B 两轨分别覆盖其中两路。 与 R6 的 MC_VCCD、R4 的三路 EC 编辑采用不同控件与调用点。本条只确认传入参数。 | [w790-a-rea](validation/r7-w790-a-rea.json) · [w790-b-rea](validation/r7-w790-b-rea.json) |
| `w790_board_bclk_clk0_equal_and_falling_single_request`<br>新增 `write_hazard` | 相等时 CLK1 跳过设置，CLK0 仍提出一次请求。方向向下时 CLK1 使用分步请求，CLK0 只提出一次目标请求。模拟记录了调用次序。 物理时钟、稳定时间和设备是否接受均待实板验证。 | [w790-d-rea](validation/r7-w790-d-rea.json) · [w790-d-sim](validation/r7-w790-d-sim.json) |
| `w790_board_bclk_rounded_readback_changes_request`<br>新增 `write_hazard` | 刷新把读数格式化为六位有效数字。用户直接点击 Apply 时，原版重新解析这段文本，与首次读取的完整精度值比较，可产生微小的校正请求。 本条归因于显示精度。计算斜坡时出现的相邻浮点数另列为执行细节。 | [w790-d-rea](validation/r7-w790-d-rea.json) · [w790-d-sim](validation/r7-w790-d-sim.json) |
| `w790_dialog_vout_exponent_always_negative`<br>新增 `display_only` | 构造阶段把低五位转换为 −32 至 −1，再用该值从原始字换算电压。改变模式字的高三位而保留低五位，所得指数及换算结果相同。 | [w790-c-rea](validation/r7-w790-c-rea.json) · [w790-c-sim](validation/r7-w790-c-sim.json) |
| `w790_dialog_single_mode_scales_both_pages`<br>新增 `display_only` | 原窗口为每个器件只采集一次模式，两页的最小和最大电压都使用该指数。在独立输入中只改变另一页的模式，两个显示值均不会重新标定。 | [w790-c-rea](validation/r7-w790-c-rea.json) · [w790-c-sim](validation/r7-w790-c-sim.json) |
| `w790_dialog_bc_rows_display_be`<br>既有 `display_only` | FAON、EHV 的实际读取已经完成，发布控件时却再次选取 VCore、FIVRA 所用的值，因而两组显示可重复。R7 将两个控制器的首次构造读数接入同一刷新。 | [r6-w790-a-rea](validation/r6-w790-a-rea.json) · [w790-c-rea](validation/r7-w790-c-rea.json) |
| `applied_after_discard`<br>既有 `display_only`<br>同项标记 `w890_board_primary_blank_apply_still_notifies_and_reads` | W790 空编辑或 R4 模拟拒绝仍出现 Applied!。W890 主板首枚 Apply 与 TR5 备用窗口第二枚 Apply 在全空时也先给出通知，再跑读回。W890 的六路回读可各自更新。 W890 D 的全部编辑为空。这组输入没有提交设置。三处按用户可见的同一无条件通知归并，原按钮和回读目标各自保留。 | [r4-w790-a-rea](validation/r4-w790-a-rea.json) · [w790-a-rea](validation/r7-w790-a-rea.json) · [w890-d-rea](validation/r7-w890-d-rea.json) · [trx50-c-rea](validation/r7-trx50-c-rea.json) |
| `w790_rail_ec_byte_timeout`<br>既有 `display_only` | W790 与 W890 的具名电压行共用这一读取器。到期仍可取得旧数据，特定的就绪次序还会重发请求。未取得载荷则保留此前显示。 R7 只观察固定读事务。R4 同时记录了另一写入路径，不能将它当成本轮的实体写入。 | [r4-w790-b-rea](validation/r4-w790-b-rea.json) · [w890-b-rea](validation/r7-w890-b-rea.json) |
| `word_ready_on_poll_51_reissues`<br>既有 `display_only` | 在已证实的轮询边界，字读取器重新发起同一读取。后续来自新一轮请求的结果可以进入具名回读行。 历史标记同时涉及读写。R7 的新观察只覆盖读。块与字节有各自实际执行的函数。 | [r4-w790-a-rea](validation/r4-w790-a-rea.json) · [global-ec-rea](validation/r7-global-ec-rea.json) |
| `word_timeout_uses_return_registers`<br>既有 `display_only` | 两字节都已到达时，窗口仍可发布数值，完成状态却未被确认。缺少高字节时，依赖这次读回的标签继续显示旧值。 | [r4-w790-a-rea](validation/r4-w790-a-rea.json) · [global-ec-rea](validation/r7-global-ec-rea.json) |
| `w790_pe_ocp_read_reuses_ec_bank`<br>既有 `display_only` | Linux 在各寄存器访问时携带银行选择，Windows 在同一次读字中复用入口选择。R5 的独立字节来源可产生不同显示。R7 复核了具名读取器的选择时机。 本轮没有重建外部切换银行的过程。 | [r5-w790-a-rea](validation/r5-w790-a-rea.json) · [global-smbus-rea](validation/r7-global-smbus-rea.json) |

### W890 的 R7 记录

| 标记、类别和历史 | 原程序中能观察到的结果 | 证据 |
|---|---|---|
| `w890_a4_b0_page0_gnr_vcore_half_page1`<br>新增 `display_only` | A4、B0 的两页接收相同非零代码时，页 0 的显示电压为页 1 的一半。同一组例子中 AC 的两页显示一致。实际电源轨标定仍待测量。 | [w890-a-rea](validation/r7-w890-a-rea.json) · [w890-a-sim](validation/r7-w890-a-sim.json) |
| `w890_board_a0_ll_quantization_changes_levels_one_and_two`<br>新增 `display_only` | 在非 GNR 的普通路径，原按钮产生的斜率代码经整数截断。将这两个代码作为独立读回分别提供给原显示函数，档位 1 和 2 分别显示为 2 和 3。 独立供给的回字验证显示换算。实板接受、保存及随后返回的数值均未测量。 | [w890-c-rea](validation/r7-w890-c-rea.json) · [w890-c-sim](validation/r7-w890-c-sim.json) |
| `w890_board_a0_low_ll_extra_read_can_leave_gate_closed`<br>新增 `write_hazard` | 同一额外读取在不同正常回复下走不同返回路径。其中一条返回时尚未恢复本次访问状态，须到后续行自己的处理阶段再观察。 风险来自读取器改变并留下控制器协议状态。对电压设定与物理电源轨的影响尚无证据。 | [w890-c-rea](validation/r7-w890-c-rea.json) · [w890-c-sim](validation/r7-w890-c-sim.json) |
| `w890_board_primary_faon_caption_depends_on_edition`<br>新增 `display_only` | Linux 标为 FAON_1.0v_In，Windows 标为 FAON_0.77v_In。两版的编辑位置、设置调用、输入上限与读回标签相同，实际电压名称仍需板级证据。 | [w890-d-rea](validation/r7-w890-d-rea.json) · [w890-d-sim](validation/r7-w890-d-sim.json) |
| `w890_board_primary_nonempty_parse_failure_reaches_zero_argument`<br>新增 `write_hazard` | 原主板首枚 Apply 先检查文本长度，再次取文本并转换。转换失败时，所选行的设置函数仍收到数值零。空框则跳过该行。 本按钮使用六个具名调用边界，记录止于参数。R4 的 W790 OCP 老标记属于另一按钮和设置路径。 | [w890-d-rea](validation/r7-w890-d-rea.json) · [w890-d-sim](validation/r7-w890-d-sim.json) |
| `w890_cd_block_ready_ignores_status_code`<br>既有 `display_only` | 就绪位和其余状态位独立。原读取器只测试就绪位，仍收取四字节并可用于 FIVRA 读数。 | [r6-w890-a-rea](validation/r6-w890-a-rea.json) · [global-smbus-rea](validation/r7-global-smbus-rea.json) |
| `w890_cd_block_ready_on_poll_51_reissues`<br>既有 `display_only` | 固定四字节块读取器在该次就绪时开始新一轮。其控制流与字读取器相似，源码是另一函数，R6 已独立建档。 | [r6-w890-a-rea](validation/r6-w890-a-rea.json) · [global-smbus-rea](validation/r7-global-smbus-rea.json) |
| `w890_cd_block_timeout_reads_four`<br>既有 `display_only` | 固定块读取器耗尽轮询后仍尝试读取四字节。依赖该返回的电压标签可得到具有完整外观的数值，数据的新鲜度仍未知。 | [r6-w890-a-rea](validation/r6-w890-a-rea.json) · [global-smbus-rea](validation/r7-global-smbus-rea.json) |

### TRX50 的 R7 记录

| 标记、类别和历史 | 原程序中能观察到的结果 | 证据 |
|---|---|---|
| `tr5_named_offset_readouts_initially_say_tmc`<br>新增 `display_only` | 两版布局为四个不同的偏移读数填入相同文本 TMC。首次刷新的中途，Qt 控件仍保留这些文本，随后分别改为各自的数值。 证据是构造函数返回前的控件内容。正常桌面是否绘出这段中间状态尚未测量。 | [trx50-d-rea](validation/r7-trx50-d-rea.json) · [wrx90-c-sim](validation/r7-wrx90-c-sim.json) |
| `tr5_fallback_core1_offset_overwrites_caption`<br>新增 `display_only`<br>同项标记 `tr5_fallback_pe_last_offset_overwrites_label_47` | Linux 将该值填入 Core1 Offset 标题。Windows 将它再次填入刚显示另一偏移值的控件。两版都保留了相邻数值控件先前的内容。 B 的初始及提交后刷新和 C 的跨版本刷新均可区分最终接收控件。 | [trx50-b-rea](validation/r7-trx50-b-rea.json) · [trx50-c-rea](validation/r7-trx50-c-rea.json) · [trx50-c-sim](validation/r7-trx50-c-sim.json) |
| `tr5_fallback_vddio_ll_readback_object_differs_by_os`<br>新增 `display_only` | 同一探测结果下，Linux 从长期存在的第二个父对象读取，Windows 从局部对象读取。两份独立回复分别使同一 VDDIO LL 标签显示 6 和 4。 | [trx50-c-rea](validation/r7-trx50-c-rea.json) · [trx50-c-sim](validation/r7-trx50-c-sim.json) |
| `tr5_fallback_ll2_reads_other_edit`<br>既有 `write_hazard` | 该路检查自身输入框是否有文字，但在已证实的设备分支上，从另一个输入框取得设置参数。R7 在两个版本的备用窗口均确认同一关系。 | [r6-trx50-b-rea](validation/r6-trx50-b-rea.json) · [trx50-c-rea](validation/r7-trx50-c-rea.json) |
| `tr5_fallback_loadline_uses_fixed_88_a0`<br>既有 `write_hazard`<br>同项标记 `tr5_fallback_pe_local_ll_addresses_follow_6c` | R6 确认 Linux 的两个局部负载线对象使用固定选择。Windows 的相应选择随探测结果变化。R7 将此前的固定选择限定为 Linux，并保留 Windows 的对应分支。 观察止于所选对象。实际设备身份与物理寻址结果仍待确认。 | [r6-trx50-a-rea](validation/r6-trx50-a-rea.json) · [trx50-c-rea](validation/r7-trx50-c-rea.json) |
| `tr5_fallback_zero_offset_displays_out_of_range_vcore`<br>既有 `display_only` | R6 以第一对电压及偏移控件观察到该选择规则。R7 的 VSOC 读回也会在偏移为零时显示电压，即使它超出同一显示检查区间。 | [r6-trx50-a-rea](validation/r6-trx50-a-rea.json) · [trx50-a-rea](validation/r7-trx50-a-rea.json) |

### Z790 的 R7 记录

| 标记、类别和历史 | 原程序中能观察到的结果 | 证据 |
|---|---|---|
| `z790_granular_minus_changes_sign_by_core_class`<br>新增 `display_only` | 以相同倍率和相同修正回复计算，P 核报告可显示 60.5，E 核报告显示 59.5。来源是原程序按核心类别选择的符号规则。 | [z790-a-rea](validation/r7-z790-a-rea.json) · [z790-a-sim](validation/r7-z790-a-sim.json) |
| `z790_granular_zero_remainder_selector_zero`<br>新增 `display_only` | 在已执行的 P 核行，两个选择器对应相同的 100 MHz 步长。相同的计数经各自分支分别给出 −100 MHz 和负零，报告中的修正倍率随之变化。 | [z790-a-rea](validation/r7-z790-a-rea.json) · [z790-a-sim](validation/r7-z790-a-sim.json) |
| `z790_ratio_report_granular_read_gates_differ`<br>新增 `display_only` | 详细报告逐个核心读取修正，总表还要求处理器分支标志及第一个配置字同时满足条件。同一组核心的两处显示可因少一次修正而不同。 | [z790-a-rea](validation/r7-z790-a-rea.json) · [z790-a-sim](validation/r7-z790-a-sim.json) |
| `z790_ocmb_ring_atom_pe_reads_after_ready`<br>新增 `display_only` | Linux 发布首个就绪回复的低字节，Windows 再读取一次。即使收到相同的初次就绪回复，两个报告也可显示不同倍率。 | [z790-b-rea](validation/r7-z790-b-rea.json) · [z790-b-sim](validation/r7-z790-b-sim.json) |
| `z790_ring_limits_pe_uses_hidden_core`<br>新增 `write_hazard` | 这两项显示时第二编辑框已经隐藏。Windows 仍读取其中的核心编号并用于对应的具名读写请求。Linux 同一行采用无核心编号的调用。 R6 记录的是另一选项忽略核心输入。R7 在正常有效编号上确认请求目标，实际写入与持久化未测量。 | [z790-b-rea](validation/r7-z790-b-rea.json) · [z790-b-sim](validation/r7-z790-b-sim.json) |
| `z790_vf_ready_sample_depends_on_edition_and_domain`<br>新增 `display_only` | Linux Core 取首个就绪回复。Linux Ring 和 Windows 的两张表还读取下一次回复，并用这次状态和数据发布列表。两次回复不同时，会改变显示的点。 | [z790-d-rea](validation/r7-z790-d-rea.json) · [z790-d-sim](validation/r7-z790-d-sim.json) |
| `z790_vf_negative_one_step_displayed_positive`<br>新增 `display_only` | 同一个负一格偏移在 Linux Ring 和两张 Windows 表中显示 +1 mV，Linux Core 显示 0 mV。既有资料记载了整数舍入差异，R7 执行了这项符号反例并补齐 Windows。 以前版本的静态资料已说明 Core 与 Cache 的整数舍入不同，尚未给出此跨版本正号显示的对照。 | [z790-d-rea](validation/r7-z790-d-rea.json) · [z790-d-sim](validation/r7-z790-d-sim.json) · [intel-vf-recovery](intel-vf-recovery.md) |
| `z790_vf_points_menu_resamples_before_display`<br>新增 `display_only` | 菜单判断有可用行后，列表取数仍使用独立采样。两域均打开时 Linux 进行四轮，Windows 进行五轮。最终显示可以不同于令菜单开窗的取样。 | [z790-d-rea](validation/r7-z790-d-rea.json) · [z790-d-sim](validation/r7-z790-d-sim.json) |
| `z790_vf_points_refresh_uses_two_show_calls`<br>新增 `display_only`<br>同项标记 `z790_vf_refresh_from_empty_ends_empty` | 对于已有行的列表，首次调用清空，第二次重新填充。对于初始空表，首次调用填入并选择行，第二次立即清空，最后没有选中项。两版的 Core 和 Ring 都有这一结果。 | [z790-d-rea](validation/r7-z790-d-rea.json) · [z790-d-sim](validation/r7-z790-d-sim.json) |

### X870E 的 R7 记录

| 标记、类别和历史 | 原程序中能观察到的结果 | 证据 |
|---|---|---|
| `x870e_smu_selector_first_match_shadows_alias`<br>新增 `display_only` | 同一标识同时满足较早的范围与较后的别名时，五行查找先选到前面的行。两组见证分别产生行 0、1，后列出的行 3、4 未被这两个输入选中。 | [x870e-a-rea](validation/r7-x870e-a-rea.json) · [x870e-a-sim](validation/r7-x870e-a-sim.json) |
| `x870e_smu_pending_reply_uses_current_selector`<br>新增 `display_only` | 请求等待期间改变选择，返回时内部后备读数来自新行。选择失效也可以与上一笔仍待处理的回调并存。 仅证实 SMU 内部选择与镜像来源。物理对象身份和实际电压均未测量。 | [x870e-a-rea](validation/r7-x870e-a-rea.json) · [x870e-a-sim](validation/r7-x870e-a-sim.json) |
| `granite_pm_policy_direct_word_can_postdate_companion_samples`<br>新增 `display_only` | 最后一次采样与发布之间发生更新时，直接发布的策略字可已为 20，而按先前采样发布的配对字仍为 16。仅凭同一表无法证明两者在同一时刻测得。 这里的数值用于识别来源，相关物理单位与实板设定回读仍未确认。 | [x870e-b-rea](validation/r7-x870e-b-rea.json) · [x870e-b-sim](validation/r7-x870e-b-sim.json) |
| `x870e_mp5_core_counter_recovery_averages_gated_zero`<br>新增 `display_only` | 被门控时两项计数输出零，但保留上次有效计数及累积间隔。恢复后的数值使用跨两轮的间隔，平均结果还包含先前的零。目标汇总行有自己的锁存状态。 核心事件、计时频率和物理单位仍待确认。R5 的目标行 8 保留计数是另一项历史记录。 | [x870e-c-rea](validation/r7-x870e-c-rea.json) · [x870e-c-sim](validation/r7-x870e-c-sim.json) |
| `x870e_apob_descriptor_size_ignored`<br>既有 `display_only` | 两个原提供者先选择符合条件的描述符。离线对照可看到描述符的声明长度与另行提供的完整容器不同。解析按实际文件长度检查，保留跨文件来源。 仅核对受支持的查找片段与已提供的容器。指针不解引用，安装中的提供者和同次开机状态仍未确认。 | [r4-x870e-b-rea](validation/r4-x870e-b-rea.json) · [x870e-d-rea](validation/r7-x870e-d-rea.json) |

### 通用菜单与配置窗口 的 R7 记录

| 标记、类别和历史 | 原程序中能观察到的结果 | 证据 |
|---|---|---|
| `startup_remove_action_targets_central_widget`<br>新增 `display_only` | 启动筛选把移除请求交给中央控件，菜单仍保留该动作的归属。是否出现在菜单中还取决于独立的可见性操作。Windows 的私有 QAction 最终状态未读取。 | [global-init-rea](validation/r7-global-init-rea.json) · [global-route-sim](validation/r7-global-route-sim.json) |
| `windows_nvl_asus_manufacturer_skips_vrm`<br>新增 `display_only` | 当产品名未命中较早规则，Windows 的已缓存 NVL 分支可凭厂商字段中的 ASUS 产生肯定判断。相邻品牌分支仍需要独立的 VRM 回复，因而相似的机器信息可走不同菜单路径。 这是原程序的菜单准入条件。六块板的真实身份字段和 VRM 响应均未在硬件上测量。 | [global-route-rea](validation/r7-global-route-rea.json) · [global-route-sim](validation/r7-global-route-sim.json) |
| `ccx_profile_zero_row_retains_prior_edit`<br>新增 `display_only` | 保存时空框写成零。加载到已有非零值的表单时，零行、空行、无效行或缺行都会保留该位置旧文字。后续行仍按原位置读取。故一次存取可留下旧设置文本。 这里只涉及内存文件与编辑框。未提交实际 CCX 设置。 | [global-profiles-rea](validation/r7-global-profiles-rea.json) · [global-profiles-sim](validation/r7-global-profiles-sim.json) |
| `profile_cancel_shows_file_error`<br>新增 `display_only` | AMD CCX 的保存/加载和 Intel Controls 的加载均将取消产生的空路径交给文件打开操作。随后分别出现 File not saved 或 Profile not loaded，需要关闭提示。 三处有独立的原槽。这里归并的是同一取消操作对用户产生的相同错误提示，保留 AMD 和 Intel 各自的文件格式与来源。 | [global-profiles-rea](validation/r7-global-profiles-rea.json) · [global-dialogs-rea](validation/r7-global-dialogs-rea.json) · [global-profiles-sim](validation/r7-global-profiles-sim.json) |
| `ccx_profile_flush_failure_has_no_notice`<br>新增 `display_only` | 在独立的文件接口返回刷新失败时，原槽仍关闭文件并返回，没有显示无法保存提示。用户仅凭窗口反馈无法确认这次保存结果。 观察覆盖文件接口返回值与界面提示，未测量真实文件的落盘结果。 | [global-profiles-rea](validation/r7-global-profiles-rea.json) · [global-profiles-sim](validation/r7-global-profiles-sim.json) |

### 有明确边界的候选项

原件或模拟器报告给出 48 个不同的标记，代码另标出 W790 的一个时钟请求行为。这 49 个名称中，4 个归入同一行为的别名，5 个归于下表的正常契约或未证实后果。另外 9 项有原件证据或既有记录，包括文件操作提示、时钟读回精度和 R6 已确认的块读取。本节中的 8 项均保留来源，独立于风险计数。[逐名核对表](validation/r7-legacy-quirks.json)

| 标记 | 判定与证据 |
|---|---|
| `wrx90e_gpio_startup_replaces_listed_group_bytes` | 固件在正常启动时按表替换列出的寄存器字节，未列出的字节在该路径上保留。R6 已涵盖第一组，R7 补齐第二组。引脚用途和实际板级后果仍待验证。 [wrx90-a-rea](validation/r7-wrx90-a-rea.json) |
| `wrx90e_tmc_service_clears_pending_before_active_pair` | 固件在单次服务中确有这项顺序。尚无外部观察者在两条操作之间读取状态、产生错误完成提示或得到错误活动值的证据。队列、镜像与活动字各自保留。 [wrx90-a-rea](validation/r7-wrx90-a-rea.json) |
| `tr5_fallback_6c_offset_write_read_methods_differ` | 原调用名及所属对象已核对。读写方法名的尾号不同，尚不足以证明实际寄存器或电源轨错配。独立供给的回读不能证实发生了误写。 [trx50-b-rea](validation/r7-trx50-b-rea.json) |
| `z790_legacy_ring_limit_read_keeps_eight_bits` | 该具名旧报告与项目通用 Uncore 页各自具有已知的八位及七位显示契约。高位可使两处数值不同。证据未表明原报告复制错位或实际倍率错误。 [z790-b-rea](validation/r7-z790-b-rea.json) |
| `startup_missing_sdk_files_skip_invalid_dll_diagnostic` | Windows 区分文件不存在和 DLL 缺少入口。Invalid DLL 仅在后一路写到标准输出。系统是否附有可见控制台及随后实际启动结果均未确认。 [global-init-rea](validation/r7-global-init-rea.json) |
| `w790_bclk_near_final_binary64_step` | 反复加法及末尾单独提交精确目标解释了相邻数值。已有时钟风险记录分别跟踪方向不对称和显示精度。这里没有额外的用户可见误差或实板后果。 [w790-d-rea](validation/r7-w790-d-rea.json) |
| `z790_adl_times_row_metadata` | 176 个 Linux 标签和值有旧捕获和固定输入。R7 另核对两版的文本发布点。Windows 各行含义、数值编辑器及成员名称的后续用途均待证。 [z790-c-rea](validation/r7-z790-c-rea.json) |
| `shared_io_protocol_and_dialog_order` | 固定模块的版本与令牌、PCI 身份谓词、独立采样、QMessageBox 的模态返回及正常子窗口关闭均有契约证据。模块的真实 errno、内核执行、板级 I/O 与设备设置结果并未验证。 [global-ioctl-rea](validation/r7-global-ioctl-rea.json) |

对实际运行的解释应保留原始请求、独立回读、错误或等待状态，以及各自的数据来源。W790、W890 与 Z790 的写侧记录止于相应的调用或协议状态。WRX90E 的内部计数尚无真实时间与电气换算依据。X870E 的独立文件继续保留 `same_boot_verified=false` 和 `mp5_commit_verified=false`。物理证据的范围可以按逐项报告核查。[WRX90E 固件](validation/r7-wrx90-a-rea.json) · [X870E 固件审计](validation/r7-firmware-audit.json) · [设置请求的证据边界](validation/r7-write-hazards.json)

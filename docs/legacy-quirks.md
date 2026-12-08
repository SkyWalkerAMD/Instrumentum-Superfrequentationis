# R1–R5 原版行为与真机安全模式建议

前六平台表记录截至 `506235e` 的 R1–R4 行为。R4 的 12 条轨道有 29 个 `legacy_quirk` 源码见证项，Curve Shaper 专项另有 1 项。其中两块 TR5 的 FD 选页拒绝共用同一段指令，下表合列。R5 从 `33c1619` 继续，新增见证按原版窗口和固件地址列于文末。右栏供未来真机模式设计，现有回放均使用模拟输入。[R4 审计](validation/r4-evidence-audit.json) · [R5 审计](validation/r5-evidence-audit.json) · [原版面板与复验入口](original-board-panels.md)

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

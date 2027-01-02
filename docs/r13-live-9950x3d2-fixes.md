# R13 物理机 9950X3D2 + X870E 实测诊断与六主线修复记录（2027-01-02）

## 1. 复测背景、实机基线与 R12 验收结果

在 `v2.0.1-r12` 上线后，于 **物理 AMD Ryzen 9 9950X3D2（Granite Ridge 双 3D V-Cache `1Ah/44h`，96 MiB × 2 = 192 MiB L3）+ ASUS ProArt X870E-CREATOR WIFI（BIOS 2604，Rocky Linux 8.10 `4.18.0-553.el8_10`）** 执行了全量纯只读实机验证（零硬件写操作）：

### 1.1 实机硬件与运行环境画像

- **CPU 与缓存拓扑**：`AMD Ryzen 9 9950X3D2 16-Core Processor`，Family `26 (0x1A)` / Model `68 (0x44)` / Stepping `0`，CPUID 签名 `0x00b40f40`，微码 `0xb40403b`。BIOS 关闭 SMT（`16` 在线逻辑核心 `0-15`，APIC ID `0..15`，2 个 CCD：`0-7` 与 `8-15`）。`amd-topology --all-cpus --l3` 实机验真 **双 3D V-Cache**：每 CCD `98304K`（`96 MiB`）L3（`cache_id 0` 与 `cache_id 1`），总计 **`192 MiB` L3**。
- **主板、固件与总线**：`ASUSTeK COMPUTER INC.` `ProArt X870E-CREATOR WIFI`（Rev 1.xx，BIOS `2604` / `12/10/2026`），Host Bridge `1022:14d8`，FCH SMBus `1022:790b (rev 71)`；实机 SMU **`0x00625700`（`98.87.0`）**，PM 表 **`0x00620205`（`2452 B`）** @ 物理地址 `0x731bd000`；主 VRM 为 **ASP2206（`0x0e`）** @ EC-SMB P1 `0x86`；Nuvoton SIO HWM `0x0290`/`0x0295`，SIO SMB `0x0200`。
- **内存与 PMIC**：2 × 32 GiB（64 GiB）G.Skill `F5-6400J3239G32G`（DDR5-4800 JEDEC，运行频率 `6400 MT/s`，Dual Rank，XMP 3.0 `Lv1-6400C32`，CRC `0x41a3`/`0x6823` 合法，该套内存条不含 EXPO 档位），位于 FCH-SMB `0xa2`/`0xa6`；Richtek PMIC 位于 `0x92`/`0x96`。
- **系统与驱动加载**：Rocky Linux 8.10（`4.18.0-553.el8_10.x86_64`，glibc `2.28`，Secure Boot 关闭，lockdown `[none]`，`amd-pstate-epp` `performance`）。`octool-cli-2.0.1-1.el8.x86_64.rpm` 与 `octool-hwio-dkms-2.0.1-1.el8.noarch.rpm` 安装通过，DKMS 为 `4.18.0-553.el8_10.x86_64` 成功编译加载 `octool_hwio`（`/dev/mydev` major `242`）。

### 1.2 R12 修复项实机验证全通

- **`amd-pm-native-read` 双路径全通（零 PAT 告警）**：在 **加载 `octool_hwio` 内核模块（`memremap(MEMREMAP_WB)`）** 与 **卸载模块直连 `/dev/mem`（无 `O_SYNC` 只读回退）** 两条路径下，`amd-pm-native-read --cpu 0 --platform granite-ridge`（含 `--map-ccd`）、`amd-pstates` 与 `r9-vrm-monitor vrmread-am5` 均返回 `rc=0`。成功完整采集 `2452 B` `0x00620205` PM 表（`FCLK 2100 / UCLK 1600 / MCLK 3200 MHz`；`SVI0 VCore = 1.2552 V / 41.03 A / 51.50 W / 29.86 °C`、`SVI1 VSOC = 1.2550 V / 13.21 A / 16.58 W / 29.86 °C`、`SVI2 VDD_MISC = 1.1000 V / 6.56 A / 7.22 W / 27.0 °C`；16 核温度 `25.9–30.0 °C`，CCD 熔丝策略 `5.625 / 5.425 GHz`）。
- **Richtek PMIC ADC 稳定延迟验证全通**：`r9-ddr5-mem spd-read --bus auto --addr auto`（`0xa2`/`0xa6`）与 `pmic-read --bus auto --addr auto`（`0x92`/`0x96`）一次通过，Richtek PMIC 实测 **`Vin = 5040 mV`、`SWA/SWB = 1450 mV set / 1455 mV live`、`SWC = 1800 mV`（`<85 °C`）**，彻底确认 R12 的 `5 ms` ADC 稳定延迟修复有效。
- **双 3D V-Cache `192 MiB L3` 验真**：`amd-topology --all-cpus --l3` 精确识别 2 CCD × 8 核、单 CCD `96 MiB` L3、总计 `192 MiB`。
- **其余只读主线基线通过**：`diagnose`、`inventory`、`cpu`、`amd-pstates`（Zen 5 `fid12-x5` `P0=5500 / P1=3000 MHz`）、`amd-umc-read`（`0x100..0xdf4` `6400 MT/s 32-38-38-58`）、`r9-amd-oc detect` / `percore-cppc` / `amdvf --op live-msr`（`5500 MHz / 1255 mV`）/ `granite-audit --boundaries-only` / `cpufunctions --op bclk-read`、`r9-vrm-monitor vrmread`、`r9-board-vrm fan-read --all`（7 通道含 `W_PUMP+2 = 3245 RPM`）、`r9-board-eng ecsmb --op scan` / `nct-sio` / `get-ac-ll`、`r9-rw-debug ecram-read` / `pci-read` / `msr-read`、`r9-whea-monitor poll`、`r9-ui-util affinity-list` 等约 75 条只读命令在 `dmesg` 中零内核 WARNING、零 PAT 告警、零 oops。

### 1.3 R13 收口的六条实机与 ELF 深度审计主线

结合实机全量只读诊断与原版 ELF（`octool-linux/octool`）交叉审计，R13 聚焦以下六条独立无重叠主线完成闭环修复：

1. **P0 内核模块 MMIO 物理地址位宽守卫与 DKMS `CLEAN=` 清理**
2. **P0 `r9-ddr5-mem memtime` 非 Intel MCHBAR 拒绝、ELF 实证 AMD UMC 自动扫描解码、实机 `0xFFFFFFFF` 寄存器守卫与 D10 GUI `--addr auto` / Discover 对齐**
3. **P1 Granite Ridge SMU `0x00625700`（`98.87.0`）只读 PBO / Curve Shaper 解锁与只读 `amd-smu-probe --profile granite-ridge`**
4. **P1 ASP2206 VSOC `0x1821` `0.5 W/LSB` 功率修复、`vrmread-ecram` Bank 4 固件实证、`asusvrm` 自动 `is_amd` 与 D04 GUI VRM Monitor 自动探测**
5. **P0 `R8LiveAmdSmuTransport::biosSmuCmd` 邮箱修复 + Zen 5 9-bit SVI3 VID、9950X3D2 双 3D V-Cache L3、2-CCD `bycore`、增量 `clkstretch`、AM5 `cpufunctions` SMBus 与 D06 GUI 对齐**
6. **P2 AM5 总线路由（`r9-dram-rgb`、`r9-board-eng pchsmb`）与 `r9-board-eng nct-sio` 自动 AMD Quirk（CLI + GUI 1:1 对齐）**

---

## 2. 六条 R13 主线逐项根因、ELF / 实机证据与实现细节

### 2.1 内核模块 MMIO 物理地址范围守卫与 DKMS 清理

- **实机现象与根因**：实机运行 `r9-ddr5-mem memtime` 与 `--sagv-read` 均返回 `-12`（`-ENOMEM`），并在 `dmesg` 留下 4 行内核 WARNING 栈追踪：`ioremap: invalid physical address 80000000013000` / `WARNING: ... at arch/x86/mm/ioremap.c:202 __ioremap_caller -> mmio_read+0x85/0x1a0 [octool_hwio]`。根因属双端缺陷：用户态未校验 Intel 厂商即读 AMD `1022:14d8` 的 PCI `0:0.0` `0x48=0x00000080` / `0x4C=0x00800000` 拼出超 48 位物理地址 `0x0080000000013000`；内核模块 `mmio_read()` / `mmio_write()` 直接调用 `ioremap()` 未先校验 x86 物理地址位宽。另 DKMS 3.5.1 安装时对 `dkms.conf` 输出 `Deprecated feature: CLEAN`。
- **实现改动（4 文件）**：
  - [port/kmod/octool_hwio.c](../port/kmod/octool_hwio.c)：在 `mmio_read()` 与 `mmio_write()` 共同调用的 `mmio_map_bounds()` 内（早于 `ioremap()` 与 `memremap()`）新增 `#ifdef CONFIG_X86` 校验：当 `boot_cpu_data.x86_phys_bits >= 32 && < 64` 且 `(base + (u64)(len - 1)) >= (1ULL << boot_cpu_data.x86_phys_bits)` 时直接返回 `-ERANGE`，保留既有 64 位回绕 `-EINVAL` 检查，跨 EL7 3.10 至 Linux 6.17 彻底拦截 `__ioremap_caller()` `WARN_ON`。`mmio_write()` 继续严格仅允许 `ioremap()`。
  - [port/tests/kmod-stubs/octool_kmod_stub_env.h](../port/tests/kmod-stubs/octool_kmod_stub_env.h) & [port/tests/kmod_stub_test.c](../port/tests/kmod_stub_test.c)：内核桩新增默认 `CONFIG_X86=1`、`struct cpuinfo_x86 { u8 x86_phys_bits; }` 与 `boot_cpu_data`（`reset_stub()` 默认 `48` 位）；新增 `test_mmio_phys_addr_bounds()` 覆盖 `0x0080000000013000ULL`（读/写返回 `-ERANGE` 且 `ioremap_calls == 0`）、`(1ULL << 48)`、跨页 `((1ULL << 48) - 4)` 64-bit 读/写、合法边界及 52 位 `x86_phys_bits` 扩展。
  - [port/packaging/dkms.conf](../port/packaging/dkms.conf)：移除已废弃的 `CLEAN=` 行。

### 2.2 `r9-ddr5-mem memtime` 非 Intel 拒绝、ELF 实证 AMD UMC 自动扫描与 `0xFFFFFFFF` 守卫、D10 GUI 对齐

- **实机与 ELF 证据**：
  - `cli/r9_d10_cmd.cpp` 与 `gui/r9_d10_ddr5_mem_widget.cpp` 的 `Memtime` 路径此前仅有 Intel `nvl|arl|gnr`（默认按 `nvl` 读 PCI `0:0.0` `0x48`/`0x4C` MCHBAR），在 AMD AM5 上触发上述 P0 `ioremap` WARNING 且无 AMD UMC 实时时序读取。
  - 对原版 ELF `AMD_UMC::AMD_UMC()`（`0x26a710..0x26ac00`）与 `AMD_UMC::Read_Value()`（`0x23bc60`）反汇编并与 9950X3D2 实机 UMC 采集交叉核对，确认 Granite Ridge 经 PCI `0:0.0` 间接 SMN `0xe0`/`0xe4` 扫描 `0x50200 + bank*0x100000`（`!= 0xFFFFFFFF` 且 `MemClkFreq` 位于 `1..65000`）并按 `0x260 + (slot/4)*0x100 + (slot%4)*4`（`(val & 0xfff) != 0x138 && != 0`）自动定位活跃刷新槽。
  - 实机 `amd-umc-read` 对 `0x100..0xdf4` 解码精确（`MemClkFreq=3200, Tcl=32, Trcdrd=38, Trcdwr=38, Tras=58, TrpAb=38, TrcAb=156, Tfaw=32, Trfc=312, GearDownEn=1, Cmd2t=0`），但 Granite Ridge 上 `0x11ac..0x121c` 全部返回 `0xFFFFFFFF`，此前仍将全 1 字解码为 68 个伪值（`Tcl=63`、`Txs=4095`、`Freq_M0=31`）。
- **实现改动（10 文件，零控件 `.h` 改动）**：
  - [gui/core/r84_s06_ddr5_mem.h](../gui/core/r84_s06_ddr5_mem.h) & [gui/core/r84_s06_ddr5_mem.cpp](../gui/core/r84_s06_ddr5_mem.cpp)：`resolveIntelMchbar()` 先读 PCI `0:0:0` `0x00`，对非 Intel（`vendor != 0x8086` 或 `0xFFFFFFFF`）在访问 `0x48`/`0x4C` 前直接返回 `-ENODEV`。
  - [gui/core/amd_umc.h](../gui/core/amd_umc.h) & [gui/core/amd_umc.cpp](../gui/core/amd_umc.cpp)：为 `UmcValue` 增加 `unmapped` 标志与 `isUmcRegisterUnmapped(raw)`——离线 `decodeAmdUmc()` 保持既有向量测试兼容并置位 `unmapped`；实机 `readAmdUmc()` 保留 56 项原始寄存器并将实机 `0xFFFFFFFF` 对应字段标为 `unmapped=true, error=-ENODATA, encoded=0`（CLI 输出 `encoded: null`）。新增 `readAmdUmcMemtime(R8LowLevelBus&, AmdUmcMemtimeOptions)`，自动扫描活跃 Bank（`0..11` 或显式 `--bank 0..22`）与刷新槽（自动发现或 `--refresh-slot 0..15`），非 AMD 返回 `-ENODEV`，永不写 `0xe4`，自动跳过 `0xFFFFFFFF` 未映射寄存器。
  - [cli/r9_d10_cmd.cpp](../cli/r9_d10_cmd.cpp)：`handleMemtime` 升级为 `--platform auto|amd|nvl|arl|gnr`（默认 `auto`），在任何 MCHBAR/MMIO/SAGV 访问前先核查 PCI `0:0.0` 厂商——`auto` 在 AMD 主机走 `readAmdUmcMemtime` 输出完整结构化 DDR5 时序（`mclk_mhz`, `mt_s`, `tcl`, `trcdrd`, `trcdwr`, `trp`, `tras`, `trc`, `tfaw`, `trfc`, `trfc2`, `trfcsb`, `trefi`, `twr`, `trtp`, `trrd_l`, `trrd_s`, `twtr_l`, `twtr_s`, `tcwl`, `gear_down_en`, `cmd2t`, `banks[]`），Intel 主机走 MCHBAR；在非 Intel 主机显式传 `nvl`/`arl`/`gnr` 或 Intel 专有标志（`--sagv-read`/`--sagv-set`/`--mchbar`/`--mc-bar`/`--trdpden`/`--reg`）时以 `-ENODEV` 拒绝且零 MMIO / 零 PCI `0x48` 访问。另为 `pmic-raw` 补充只读 `--addr auto`。
  - [gui/r9_d10_ddr5_mem_widget.cpp](../gui/r9_d10_ddr5_mem_widget.cpp)：`Memtime` 页新增 `Auto (AMD UMC / Intel NVL)`（默认）与 `AMD UMC (AM5 / TR5)` + `d10MemtimeReadAmdUmcBtn`，所有 Intel MCHBAR/SAGV/OCMB/GNR 读写先校验 `0x8086`（非 Intel `-ENODEV`，AMD UMC 写 `-EOPNOTSUPP`）；为 SPD、PMIC、PMIC Raw 补齐 `Auto` 选项与 `Discover` 按钮（严格 Qt 5.12 API、零构造 I/O、选 `Auto` 时写入 fail-closed `-EINVAL`）。
  - 测试：[gui/tests/memory_core_test.cpp](../gui/tests/memory_core_test.cpp)、[gui/tests/r84_s06_core_test.cpp](../gui/tests/r84_s06_core_test.cpp)、[cli/tests/r9_d10_cli_test.cpp](../cli/tests/r9_d10_cli_test.cpp)、[gui/tests/r9_d10_gui_test.cpp](../gui/tests/r9_d10_gui_test.cpp)。

### 2.3 Granite Ridge SMU `0x00625700`（`98.87.0`）只读 PBO / Curve Shaper 解锁与只读 `amd-smu-probe`

- **实机与代码根因**：实机 BIOS `2604` 运行 SMU `0x00625700`（`98.87.0`），R11 仅在 `amd-pm-native-read` 放行该版本，而 `gui/core/amd_pbo.cpp` 仍把 4 条只读命令（`amd-pbo-capabilities`、`amd-pbo-fmax-read`、`amd-pbo-scalar-read`、`amd-curve-shaper-read`）全部硬锁在 `0x00625400`（`98.84.0`），在发出查询前即返回 `-95`（`-ENOTSUP`）。同时 `amd-smu-probe` 仅允许 `shimada|phoenix|gpt`，缺少 Granite Ridge 探测档位。
- **实现改动（11 文件）**：
  - [gui/core/amd_pbo.h](../gui/core/amd_pbo.h) & [gui/core/amd_pbo.cpp](../gui/core/amd_pbo.cpp)：新增 `isSupportedGraniteReadSmuVersion()` 严格仅放行 `0x00625400u`（`98.84.0`）与 `0x00625700u`（`98.87.0`）（`0x00625401`/`0x00625500`/`0x00625800` 等仍 `-ENOTSUP`）。通过内部 `*Impl(..., bool allowReadOnlyVersions)` 使 4 条只读查询放行 `98.87.0` 并保留前后精确版本一致复核（版本漂移 `98.84.0 <-> 98.87.0` 返回 `-EAGAIN`）；**全部 6 条 Granite Ridge 写路径**（`setAmdPboFmax`/`setAmdPboScalar`/`setAmdPboLimit`/`setAmdOcMode`/`setAmdAllCoreCurve`/`setAmdCurveShaper`，含 no-op 写）在 Compare/Pre-write/Verify 全阶段均传 `allowReadOnlyVersions=false`，继续严格钉死仅 `0x00625400u`（在 `98.87.0` 上立即 `-ENOTSUP`、零写入）。`same_boot_verified=false`、`mp5_commit_verified=false`、`runtime_write_enabled=false` 及 `supported_firmware_version: "0x00625400"` 完整不动。
  - [gui/core/amd_smu.h](../gui/core/amd_smu.h) & [gui/core/amd_smu.cpp](../gui/core/amd_smu.cpp)：新增 `SmuProfile::GraniteRidge`（`family=0x1a, model=0x44`, PCI `1022:14d8`, RSMU `0x3b10524`/`0x3b10570`/`0x3b10a40`）与 `probeSmu()` 可选 model 校验；`allowedSmuMessage(SmuProfile::GraniteRidge, ...)` 对全部操作码保持 `false`（`sendSmu()` 在硬件访问前返回 `-EINVAL`）。
  - [cli/commands.cpp](../cli/commands.cpp)：`parse()` 顶层命令集保持不变（`check-r7-coverage.py --check` exit 0）；在 `0x00625700u` 上，`amd-pbo-capabilities` 明确输出 `limit_commands_available`/`fmax_command_available`/`all_core_curve_command_available: false`，`amd-pbo-scalar-read` 输出 `write_available: false`，`amd-curve-shaper-read` 输出 `write_ready: false`；仅对 `amd-smu-probe` 开放 `--profile granite-ridge`，`amd-smu-read`/`amd-smu-send` 在 `parse()` 继续以退出码 `2` 拒绝。
  - 测试：[gui/tests/amd_granite_controls_core_test.cpp](../gui/tests/amd_granite_controls_core_test.cpp)、[gui/tests/amd_granite_fmax_core_test.cpp](../gui/tests/amd_granite_fmax_core_test.cpp)、[gui/tests/amd_granite_scalar_core_test.cpp](../gui/tests/amd_granite_scalar_core_test.cpp)、[gui/tests/amd_granite_curve_core_test.cpp](../gui/tests/amd_granite_curve_core_test.cpp)、[gui/tests/amd_granite_shaper_core_test.cpp](../gui/tests/amd_granite_shaper_core_test.cpp) 与 [cli/tests.cpp](../cli/tests.cpp)（不改变 `--emit` `1780` 份计数）。

### 2.4 ASP2206 VSOC `0x1821` 功率修复、`vrmread-ecram` 固件实证、`asusvrm` 自动 `is_amd` 与 D04 GUI 自动探测

- **实机与 ELF 证据**：
  - 9950X3D2 实机 `vrmread-am5`（`vrm_code: "0x0e"`）的 VCore（`1257.81 mV / 40.5 A / 50 W / 29 °C`）及 VSOC 电压/电流/温度（`1257.81 mV / 13.125–13.375 A / 29–30 °C`）与 Granite Ridge PM 表 `SVI0`/`SVI1`（`SVI1 = 1.2550 V / 13.21 A / 16.58 W / 29.86 °C`）完全一致，唯独 VSOC `pout_w` 报 **`264 W`**（16× 虚高）。只读转储 ASP2206（`0x86`）Page 1 寄存器 `0x96`（`READ_POUT`）实测原始值为 **`0x1821`**（高 5 位 `0x1800` / Linear11 `exp=+3`，尾数 `0x21 = 33`）：R12 仅在 `(raw & 0xf800u) == 0u` 时走 `/16`，使 `0x1821` 落回 `r8DecodeLinear11(0x1821) = 33 × 8 = 264 W`，实际功率为 `(raw & 0x03ffu) * 0.5 = 16.5 W`（与 SVI1 `16.58 W` 吻合度 99.5%）。
  - `vrmread-ecram` 在 X870E 实测 `Rail0 pout_w=200`、`Rail1 pout_w=8`。对照原版 ELF（`VRM_ECRAM` `0x3c50e0..0x3c5210`、`vrmread_free_ecram::starter` `0xa3e0f0`、`MainWindow::on_actionVRM_triggered` `0x909056..0x90a733`）与实机 Bank 4 转储（`EC[4,0x17..0x1e]` Rail 1 = `00 1E 00 0D 04 E9 00 08` -> 原始 BE16 `Pout=8`；Rail 0 `0x00C8=200` 源自 EC 固件直接按 Linear11 解码 ASP2206 `0x1819`），确认这是 X870E EC 固件行为而非代码缺陷——原版 ELF 仅对 `checkvrm()==0x14`（TR5/WRX90E/TRX50 或 X670 `0xa0`）分派 `VRM_ECRAM`（输出标定 1 W/LSB），绝不对 ASP2206（`0x0e`）使用该路径；因此保持原始 BE16 语义不做臆测缩放。
  - `r9-board-vrm asusvrm` 省略 `--amd` 时虽读出 `vrm_code: "0x0e"` 与 `vcore_mv: 1275`，却输出 `"is_amd": false`；D04 GUI `R9D04VrmMonitorPanel::pollOnce()` 未自动探测而默认回退 `0x17`/`Vrm3701`。
- **实现改动（8 文件，零 `.h` 改动）**：
  - [gui/core/r8_bus_vrm.cpp](../gui/core/r8_bus_vrm.cpp)：`R8Vrm2206::readWord(0x96u)` 在 `SafeHardwareWrite` 且 `loop_ == 1u` 时新增 `(raw & 0xf800u) == 0x1800u` -> `(raw & 0x03ffu) * 0.5` W（`0x1821 -> 16.5 W`、`0x181C -> 14.0 W`、`0x1C21 -> 16.5 W`、`0x1800 -> 0.0 W`），保留 `(raw & 0xf800u) == 0x0000u` -> `/16.0` W 及负指数 Linear11；`FaithfulElfReplay` 严格保留原版 ELF `0x3bac10` Linear11（`0x1821 -> 264.0 W`）。
  - [gui/core/r84_s02a_board_vrm.cpp](../gui/core/r84_s02a_board_vrm.cpp)：在 `pollVrmEcramRail()` 记录 ELF 地址与实机 Bank 4 证据。
  - [cli/r9_d04_cmd.cpp](../cli/r9_d04_cmd.cpp)：`asusvrm` 新增 `--intel` 与 `--amd --intel` 互斥保护（`rc=2`, `-EINVAL`，零硬件访问），未显式指定时经 `isAmdPciHost()`（PCI `0:0.0` `0x1022`/`0x1002`）自动判定 `isAmd` 并透传至 `checkVrm()` 与 `AsusVrmController::init()`。
  - [gui/r9_d04_board_vrm_widget.cpp](../gui/r9_d04_board_vrm_widget.cpp)：以 Qt 5.12 兼容动态 `QObject` 属性（零 `.h` 改动、零构造 I/O）在 `R9D04VrmMonitorPanel::pollOnce()` 首次轮询无手动覆盖时自动 `checkVrm()`（含 AM5 `0x80` 回退）并一次性同步 `vrmCodeSpin_`/`vrmTypeCombo_`，尊重用户手动修改。
  - 测试：[gui/tests/r8_bus_vrm_core_test.cpp](../gui/tests/r8_bus_vrm_core_test.cpp)、[gui/tests/r84_s02a_core_test.cpp](../gui/tests/r84_s02a_core_test.cpp)、[cli/tests/r9_d04_cli_test.cpp](../cli/tests/r9_d04_cli_test.cpp)、[gui/tests/r9_d04_gui_test.cpp](../gui/tests/r9_d04_gui_test.cpp)。

### 2.5 `biosSmuCmd` 邮箱修复、Zen 5 9-bit VID、9950X3D2 双 V-Cache、2-CCD `bycore`、增量 `clkstretch` 与 D06 GUI 对齐

- **ELF 审计与实机根因**：
  - **P0 BIOS-SMU 邮箱错误**：原版 ELF `.data`（`0x1c983a0..0x1c983d8`）与 `smu_cmd2`（`0x222890`）/ `Wr_SMU_arg`（`0x222010`）/ `retrieve_message2`（`0x2221a0`）经 PCI `0xf8`/`0xfc` 访问默认 BIOS-SMU 邮箱 `SMU_DATAPORT=0x03b10530`、`SMU_IOPORT=0x03b1057c`、`SMU_ARG0..5=0x03b109c4..0x03b109d8`（`set_to_shimada()` `0x2208e0` 切至 `0x03b10930/0x03b1097c/0x03b109c4`），仅 `MP1_C2PMSG`（`0x222c60`）走 RSMU `0x03b10524/0x03b10570/0x03b10a40`。此前 `r84_s03_amd_oc.cpp` 误将 `biosSmuCmd` 路由到 RSMU，影响全部 `r9-amd-oc` 实机 SMU 操作。
  - **Zen 5 9-bit SVI3 VID 截断与 9950X3D2 双 V-Cache / 2-CCD 缺口**：`decodeAmdMsrC0010293` 仅解 8 位 VID 丢弃 bit 32 `CpuVid[8]`；`AmdPStateConfig::vid`、`--vid` 与 GUI `cfPStateVidSpin_` 仅限 `0..255`；`detectAmdPlatformContext()` 未通过 CPUID `0x8000001D` 区分双 3D V-Cache `192 MiB` L3；`flushCacheX3dBounded` 上限（`198.4 MiB`）逼近 192 MiB L3；`resolveAmdVfButtonDispatch()` 未覆盖 `isGranite`/`isShimada`；`evaluateByCoreStep()` 硬编码 4 核/CCX 导致 16 核 2-CCD CPU 越界写 CCD 2/3。
  - **实机 `clkstretch`、AM5 `cpufunctions` SMBus 与 D06 GUI 偏差**：实机 `clkstretch` 仅采 1 次累计开机 APERF/MPERF，永远停在 `samples_ingested=1, target_samples=20`；`cpufunctions smbus-read/write/dram-mv` 硬连 Intel `0xefa0`；D06 GUI `probePlatformLive()` 用默认旋钮值覆盖 CPUID 探测结果，且三处 V/F 与 CPPC 调用漏传 `isZen5`。
- **实现改动（7 文件，零控件 `.h` 改动）**：
  - [gui/core/r84_s03_amd_oc.h](../gui/core/r84_s03_amd_oc.h) & [gui/core/r84_s03_amd_oc.cpp](../gui/core/r84_s03_amd_oc.cpp)：修正 `biosSmuCmd` 至 `0x03b10530/0x03b1057c/0x03b109c4`（Granite/Raphael/legacy）与 `0x03b10930/0x03b1097c/0x03b109c4`（Shimada），保持 `mp1SmuCmd` 走 RSMU 及 GPT/Strix Halo 走 `0x03b10528/0x03b10578/0x03b10998`。Zen 5 解码完整 9-bit SVI3 VID（`bit 32` + `[21:14]`），拓宽 `AmdPStateConfig::vid` 为 `uint16_t` 并在 `applyAmdPState()` 支持 `0..511` 且无条件更新 bit 32（离线 `decodeR84S03AmdVf` 支持可选 `msr_c0010293_hi`）。`detectAmdPlatformContext()` 查询 CPUID `0x8000001D` 计算 `l3PerCcdBytes`/`l3TotalBytes`/`isX3d`/`isDualX3d`（精准区分 9950X3D2 `96×2=192 MiB`、9950X3D 非对称 `96+32=128 MiB`、9950X `64 MiB`、9800X3D `96 MiB`），将 `kAmdX3dFlushSafeMaxWords` 提升至 `33554432u`（256 MiB）并新增 `recommendedFlushCacheX3dWords()`；新增 `isKnownGraniteBrandSku()` 并修复 `resolveAmdVfButtonDispatch()`；`ByCoreTelemetry::ccxCount` 驱动 `evaluateByCoreStep()` 按实际 `ccxActive` 与 `coreCount / ccxActive` 执行循环。
  - [cli/r9_d06_cmd.cpp](../cli/r9_d06_cmd.cpp)：`detect --json` 输出 L3/X3D 字段；`cpufunctions` 放宽 `--vid 0..511` 与 `--flush-words` 上限，并在 AMD 主机通过 `i2c-dev`（PIIX4）-> `ensureAmdFchSmb` 路由 `smbus-read`/`smbus-write`（port 0）与 `dram-mv`（永不触碰 `0xefa0`）；`amdvf` 新增 `--granite`；`bycore` 支持 `--ccx-count` 与自动拓扑；`clkstretch` 新增 `--samples N`（默认 `20`，`1..100`）与 `--interval-ms M`（默认 `15`，`0..500`）采用无符号增量 `APERF`/`MPERF`（参考 P0 `0xC0010064`，`dMperf == 0` 计空闲 `c0Pct = 0`）。
  - [gui/r9_d06_amd_oc_widget.cpp](../gui/r9_d06_amd_oc_widget.cpp)：修复 `probePlatformLive()` 保留 CPUID 探测值并导出 L3/X3D 状态；`sampleAmdVfMsrLive()`、`decodeAndPlotAmdVfMsrOffline()` 与 `decodePercoreCppcOffline()` 补传 `isZen5`；`cfPStateVidSpin_` 扩至 `0..511`；`evaluateByCoreLive()` 传入 `ccxCount`；`runCpuFuncSmbusOp()`/`applyCpuFuncAsusDram()` 在确认写入后按 AM5 `i2cDev -> ensureAmdFchSmb` 路由（严格 Qt 5.12 API、零构造 I/O）。
  - 测试：[gui/tests/r84_s03_core_test.cpp](../gui/tests/r84_s03_core_test.cpp)、[cli/tests/r9_d06_cli_test.cpp](../cli/tests/r9_d06_cli_test.cpp)、[gui/tests/r9_d06_gui_test.cpp](../gui/tests/r9_d06_gui_test.cpp)。

### 2.6 AM5 总线路由（`r9-dram-rgb`、`r9-board-eng pchsmb`）与 `nct-sio` 自动 AMD Quirk（CLI + GUI 1:1）

- **实机与 ELF 根因**：实机 `r9-dram-rgb probe` 默认连接 Intel `mbsmb`（`0xefa0` -> `-16 EBUSY`）且无 `amd-fch-smb` 选项；`r9-board-eng pchsmb --op scan` 仅扫描 Intel `0xefa0` 返回空数组 `[]`；原版 ELF `SIO::SIO`（`0x4c399f..0x4c3a33`）会自动探测 PCI `0:0.0` `1022:14b5` / `1022:14d8` 并启用 `amd_quirk=1`（`LDN 0x0B CR 0x30 = 0x03`），而此前 `nct-sio` 要求手工指定 `--amd-quirk`。
- **实现改动（8 个 `.cpp`，零 `.h` 改动）**：
  - [cli/r9_d01_cmd.cpp](../cli/r9_d01_cmd.cpp) & [gui/r9_d01_live_panels_widget.cpp](../gui/r9_d01_live_panels_widget.cpp)：`r9-dram-rgb` 新增 `--bus auto|amd|amd-fch-smb|mbsmb|ecsmb|nvl-i2c|i2c`（默认 `auto`，拒绝在 AMD 端口 I/O FCH 上使用 `--smbus-mmio-base`）；AMD 主机优选 `/dev/i2c-*` PIIX4 -> `ensureAmdFchSmb()`（`0x0B00`），失败亦永不回落 Intel `0xefa0`；支持 `R8AmdFchSmbTransport::txRx` 1 字节 Send Byte（`kFchSmbProtoByte`）与 Linux `i2c-piix4` `-EOPNOTSUPP` 回退；GUI `R9D01DramRgbHost` 1:1 镜像（零构造 I/O、Qt 5.12 API）。
  - [cli/r9_d05_cmd.cpp](../cli/r9_d05_cmd.cpp) & [gui/r9_d05_board_eng_widget.cpp](../gui/r9_d05_board_eng_widget.cpp)：`pchsmb` 新增 `--bus auto|amd|amd-fch-smb|pch|i2c-dev`（省略 `--io-base` 时默认 `auto`，显式 `--io-base` 或 Intel 主机保留 `mbSmb`，拒绝 `--bus i2c-dev --io-base`），AMD 经 `ensureAmdFchSmb()` 支持 scan/byte/word/block/send-rec(`txRx`)/quick 且零 `0xefa0` 触碰；`nct-sio` 新增 `detectAmdSioQuirk()` 探测 PCI `0:0.0` `1022:14b5` / `1022:14d8` / `1022:14e8` 自动开启 `amdQuirk` 并支持 `--no-amd-quirk` 覆盖（`--amd-quirk --no-amd-quirk` 返回退出码 `2` 且零工厂调用）；GUI 同步新增 `r9D05PchSmbBusCombo` 与 `r9D05NctSioAmdQuirkCombo`（零构造 I/O）。
  - 测试：[cli/tests/r9_d01_cli_test.cpp](../cli/tests/r9_d01_cli_test.cpp)、[gui/tests/r9_d01_gui_test.cpp](../gui/tests/r9_d01_gui_test.cpp)、[cli/tests/r9_d05_cli_test.cpp](../cli/tests/r9_d05_cli_test.cpp)、[gui/tests/r9_d05_gui_test.cpp](../gui/tests/r9_d05_gui_test.cpp)。

---

## 3. 安全红线与未修改边界

- **ABI / HAL 锁定零变更**：[port/abi/octool_hwio_abi.h](../port/abi/octool_hwio_abi.h)、[port/hal/octool_hwio.c](../port/hal/octool_hwio.c) 与 [port/hal/octool_hwio.h](../port/hal/octool_hwio.h) 的 SHA-256 锁定指纹 100% 未变。
- **写路径严格拦截**：
  - `port/kmod/octool_hwio.c::mmio_write()` 严格仅允许 `ioremap()`，绝不对 WB 保留内存做写映射，并受 `mmio_map_bounds()` x86 物理地址位宽守卫。
  - Granite Ridge SMU `0x00625700`（`98.87.0`）仅开放只读查询；全部 6 条 Granite Ridge PBO / OC / Curve / Curve Shaper 写路径严格钉死 `0x00625400`（在 `98.87.0` 上以 `-ENOTSUP` 阻断且零写入）；`amd-smu-read` / `amd-smu-send` 继续拒绝 `--profile granite-ridge`。
  - X870E 诚实边界标志（`same_boot_verified=false`、`mp5_commit_verified=false`、`runtime_write_enabled=false`）、`FlashEC` / `SlipstreamEC --live` `-EPERM`、`0xCF9` 双门禁以及 Shimada 专用命令（`amd-curve-read` / `amd-ln2-read` / `amd-core-performance-read` / `amd-power-adjustment-read`）均保持不变。
- **板型特定项与保留范围**：ProArt X870E 无 `0x28` 调谐芯片（`r9-am5-tuners refresh` 返回 NACK `-6` 属预期）与独立 VMisc/VDDIO 控制器；`amd-pstates` 对 `1Ah/44h` 电压电气编码继续标记 `unavailable`/`unsupported_model` 不做猜测；AMD EXPO 1.1（`0x11`）受既有 R3/R4 钉死测试约束且本机内存仅含 XMP 3.0，R13 暂保持原状。

---

## 4. 本地验证与云端 CI / 实机复测状态

### 4.1 本地已运行通过（静态 Clang 23.1.7 `-static -std=c++11 -O2 -Wall -Wextra -Werror` 与 Python 门禁）

- **内核守卫与打包**（主线 2.1）：`port/ci/validate-local.py` PASS（`abi_unchanged_hal_fix_pinned: true`, `docs_links: pass`, `source_archive: deterministic`）；`python -m unittest port/tests/test_portability.py -v` **11/11 PASS**；`port/kmod/octool_hwio.c`（`-std=gnu89 -Wdeclaration-after-statement` 覆盖 6 套内核桩 `3.10`/`4.18`/`5.14`/`6.2`/`6.8`/`6.17`）与 `port/tests/kmod_stub_test.c`（`-std=gnu11` 覆盖 `6.2`/`6.8`/`6.17`）静态语法告警零错误通过。
- **D10 Memtime & AMD UMC**（主线 2.2）：`memory_core_test`（18 组）、`umc_capture_core_test`（8 组）、`r84_s06_core_test`（8 组 / 742 断言）、`r9_d10_cli_test`（726 检查）全通；**3/3 变异测试全击杀**。
- **Granite SMU/PBO 只读解锁**（主线 2.3）：**18/18 核心测试套件 PASS**（含 5 项 Granite 套件、`amd_granite_{pm,mapping,core_status}_core_test`、9 项 PBO/Curve/OC 套件与 `platform_core_test`）；`check-r7-coverage.py --check` PASS（exit 0）；`cli/commands.cpp` 与 `cli/tests.cpp` `-fsyntax-only -Werror` PASS。
- **ASP2206 & D04 VRM**（主线 2.4）：`r8_bus_vrm_core_test`（11 组）、`r84_s02a_core_test`（10 套件）、`r9_d04_cli_test`（6/6 套件）全通；**4/4 变异测试（5/5 目标运行）全击杀**。
- **AMD OC & D06**（主线 2.5）：120 TU 零告警构建，`r84_s03_core_test`（9 组）与 `r9_d06_cli_test`（11 子命令全量回归）全通；**6/6 变异测试（10/10 运行）全击杀**。
- **AM5 总线 D01 / D05**（主线 2.6）：`r9_d01_cli_test`（9 命令）与 `r9_d05_cli_test`（158 次调用）全通；**4/4 变异测试全击杀**。

### 4.2 未运行项（等 CI 与实机复测）

- **Linux 原生 `kmod_stub_test` 运行、11 发行版 Linux Kbuild / DKMS 编译与 QEMU `insmod` 验证**：未运行，等 CI。
- **Linux Qt5 GUI 编译与 `r9_d01` / `r9_d04` / `r9_d05` / `r9_d06` / `r9_d10` GUI 测试套件（Qt 5.12.8 & Qt 5.15）**：未运行，等 CI。
- **Linux 原生 `cli_test`、`cli/test_process.py`、`cli/test_r4..r7_platforms.py` 与多编译器全矩阵（GCC / ASan / UBSan / 11 发行版 RPM/DEB 打包）**：未运行，等 CI。
- **物理 AMD Ryzen 9 9950X3D2 + ASUS ProArt X870E-CREATOR WIFI（Rocky Linux 8.10）`v2.0.1-r13` 实机复测**：未运行，等 CI 产出 RPM/DKMS 安装包后复测确认 `memtime` 零 `ioremap` WARNING + AMD UMC 时序读出、4 条 Granite PBO/Curve Shaper `98.87.0` 只读查询、ASP2206 VSOC `16.5 W`、`r9-dram-rgb`/`pchsmb`/`nct-sio` AM5 自动路由及 `clkstretch` 20 采样完成。

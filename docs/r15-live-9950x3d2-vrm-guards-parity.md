# R15 物理机 9950X3D2 满载 88 命令验收、VRM/DMI/PF 实证修复、全域 Intel 实时安全守卫与 GUI ↔ CLI 1:1 收口（2027-01-02）

## 1. `v2.0.1-r14` 物理机满载 88 命令纯只读验收（16 核 `stress` ~242 W PPT，`dmesg` Δ = `0`）

在 `v2.0.1-r14`（提交 `e597f85e15b4568160ef0bdfc76c1c70ddec9ab1`，`2027-01-02T13:48:42+09:00`）全部 **6/6 GitHub Actions 工作流**（`portable core` `4/4`、`portability` `26/26`、`headless CLI` `13/13`、`R9 GUI Qt5 Tests` `3/3`、`R10 static analysis, sanitizer fuzz and selftests` `3/3`、`release` `v2.0.1-r14` 47/47 资产、`0` 份 `test-signed.ko`）全绿发布后，R15 于 **2027-01-02（Asia/Tokyo JST）** 在物理 **AMD Ryzen 9 9950X3D2（Granite Ridge 双 3D V-Cache `1Ah/44h`，`96 MiB × 2 = 192 MiB L3`）+ ASUS ProArt X870E-CREATOR WIFI（BIOS `2604`，`64 GB G.Skill F5-6400J3239G32G`，Rocky Linux 8.10 `4.18.0-553.el8_10.x86_64`，SecureBoot 关闭，`lockdown: [none]`）** 上完成了 EL8 全套 RPM（`octool-hwio-dkms`、`octool-cli`、`octool`，上传至 `/mnt/` 且双端 SHA-256 一致，`dnf install -y` 零 DKMS `CLEAN` 告警，`modprobe octool_hwio` 加载 `/dev/mydev` major 242）全新安装与 **88 命令纯只读实机验收及 13 域全量扫描**（接续 [R14 桌面 GUI 验收与收口记录](r14-live-9950x3d2-gui-writes-polish.md)）。

- **安全门禁与负载工况**：实测期间主机持续运行 **16 路 `stress` 满载任务**（CPU 利用率 ~`99.5%`，`load_1m = 16.4–18.0`，全核手动 `5500 MHz`，SMT 关，DDR5-6400，封装功耗 **~242 W PPT**）。遵循非空闲禁止写入红线，全程严格保持 **100% 只读、零硬件写入**（`writePercoreCppc` 实机写测试安全跳过；只读 `percore-cppc --op read --cpu 15` 读得 `max_perf=166, nom_perf=166, des_perf=0, epp=0, freq_mhz=5475`）。
- **总结果**：**88/88 命令** 全部正常完成，**`dmesg` 增量 = `0`（`1334 -> 1334`）**，0 内核 WARNING、0 崩溃、0 P0 安全故障。

| 序号 | R14 验收项 | 物理 9950X3D2 `v2.0.1-r14` 实测结果 | `dmesg` Δ | 状态 |
| --- | --- | --- | ---: | --- |
| 1 | `amd-pstates --cpu 0` / `--cpu 15` | `ok:true`，`family:26, model:68`，`layout:"fid12-x5"`，**`electrical_encoding:"svi3"`**，`vid_bit_positions:"32,21:14"`；**P0**：`0x800000004ab3444c` -> `5500 MHz / VID 205 / 1270 mV / 4.2 A`；**P1**：`3000 MHz / VID 121 / 850 mV / 3.0 A` | `0` | **PASS** |
| 2 | `amd-smu-read --cpu 0 --profile granite-ridge --message 1\|2\|5` | 3 项均 `rc=0, ok:true, response:0x00000001`：`msg 1 -> 0x00000001`、**`msg 2 -> 0x00625700`**、**`msg 5 -> 0x00620205 / 0x00000994 (2452 B)`** | `0` | **PASS** |
| 3 | SMU / PBO 负向写门禁与 `--help` | `amd-smu-read --message 3` / `0x56` -> **`rc=2, error:-22`**；`amd-smu-send --profile granite-ridge --apply` -> **`rc=2, error:-22`**；`amd-pbo-fmax-set --expect-caps 0x000001e7 --apply` -> **`rc=3, error:-95 (-ENOTSUP), write_attempted:false`**；`--help` 仅在 `probe`/`read` 列出 `granite-ridge`、在 `send` 排除 | `0` | **PASS** |
| 4 | `v2.0.1-r14` EL8 桌面 GUI RPM | `ldd /opt/octool/bin/octool-real` **`0` 缺失库**；Polkit 策略已安装；`octool --diagnose` `rc=0`（`version:"2.0.1"`, `module_loaded:true`, `helper_installed:true`）；`QT_QPA_PLATFORM=offscreen`（`timeout 8`, `rc=124`, 0 崩溃/段错误）产出 **22 张实机 PNG**（最小 `54.6 KB`） | `0` | **PASS** |
| 5 | DDR5 SPD / PMIC / UMC（`D10`） | `spd-read --bus auto`（`0xa2`/`0xa6`, `amd-fch-smb`）：`F5-6400J3239G32G` 32 GiB 2R，CRC 有效，XMP 3.0 `Lv1-6400C32` 有效（`expo.present:false`，XMP-only 内存）；`pmic-read`：2× Richtek `0x92/0x96`（`SWA/B 1455 mV, SWC 1800 mV`）；`memtime`：AMD UMC `DDR5-6400 32-38-38-58 tRFC=943`；`memtime --platform nvl` 干净拒绝 `-19 -ENODEV`；`amd-umc-read --refresh-slot 2` 干净拦截 `0xFFFFFFFF`（`-61`） | `0` | **PASS** |
| 6 | 16 核满载 PM（242 W）与 VRM 交叉印证 | 稳态二次 `0x00620205` PM 采集：**`W20..W25 = [212.21, 15.71, 7.83, 4.25, 1.0, 1.0]` -> 求和 `242.00 W`**，**`W26 Socket = 241.99 W`**，**`W3 PPT = 241.98 W`**（**`0.01 W` 吻合**）；`W9 TDC = 177.56 A`（= `SVI0 177.56 A`）；`W11 Tctl = 63.99 °C`（= Core Row 2 最高 `63.63 °C` 及 NCT-SIO `TSI0_TEMP 64 °C`）；`CCD Row 8 = [12423, 12474]`；与同步 `vrmread-am5`（`VCore 1199.2 mV / 174.5 A / 210 W / 39 °C`、`VSOC 1253.9 mV / 12.5 A / 15.5 W / 42 °C`）、`amdvf`（`5500 MHz, 1195 mV`）、`clkstretch`（`5499.86 MHz`, 0 拉伸）一致 | `0` | **PASS** |
| 7 | 13 域全量只读扫描 | `D01`（`dram-rgb probe` `0xe2/0xe6`、`mount-compass`、`force-sensor`、`gpt-mb`）、`D02`（`whea-monitor` 0 错、`cryo-cooler`、`serial-monitor`）、`D03`（`msr/pci/ecram` + 非法 `mem-read` `-34 -ERANGE`）、`D04`（`vrmread`/`vrmread-am5`/`asusvrm`/`vlatch`/`dos`/`dyn-edc`/`fan-read --all`）、`D05`（`ecsmb`/`pchsmb` 扫描、`nct-sio` 自动 AMD quirk、`get-ac-ll`、`r9-flashec` H01 拦截）、`D06`（`detect` 双 X3D `192 MiB L3`、`bclk-read 100 MHz`、`percore-cppc`、`clkstretch`、`amdvf`、`granite-audit`）、`D07`（`launch-audit`）、`D10`（`spd/pmic/memtime/ckd/rcd`）、`D11`（`affinity-list`、`vclamp-monitor`）、`D12`（`bt-remote`）、`D13`（`i3c` 目录/CCC/错误表）全部通过；`r9-am5-tuners refresh` 按预期返回 `-6 -ENXIO`（`mux_restored:true`）；EL8 `4.18` 无 `spd5118`/`k10temp` 驱动属内核预期 | `0` | **PASS** |
| 8 | `writePercoreCppc` 实机写入 | 满载 16 核 `stress`（`load 18.0`）下安全跳过，保持 100% 只读 | `0` | **SKIPPED (SAFE)** |

### 实机满载暴露的 P1/P2 缺陷清单（直接驱动 R15 全部修复）

- **P0 故障**：**0**（无内核 WARNING、无崩溃、所有写/H01 门禁成立）。
- **P1（满载实测暴露的遥测与平台识别缺陷）**：
  1. `r9-vrm-monitor vrmread-am5` / `vrmread`（`D04`）：ASP2206 在 210–214 W 负载下输出指标精确，但输入指标 `iin_a: 0.125 A`、`pin_w: 2 W` 处于噪声底。
  2. `r9-vrm-monitor vrmread-ecram`（`D04`）：`Rail0`（`1195 mV, 176 A`）与 `Rail1`（`1253 mV, 12 A`）电压/电流精确，但 `pout_w` 错报为 `72 W` / `80 W`（Rail0）及 `248 W` / `0 W`（Rail1）。
  3. `r9-vrm-monitor vrmread-free`（`D04`）：未传 `--vrm-type` 时在 ProArt X870E 报 `rc=3, error=-5`（`"VrmReadFreeView poll failed on Loop0"`）。
  4. `r9-board-vrm vclamp`（`D04`）与 `r9-ui-util vclamp-monitor`（`D11`）：省略 `--amd` 时未自动识别 AMD 主机，且 `vclamp-monitor` `board_product` 为空串。
  5. `r9-ui-util pf-monitor --live-msr`（`D11`）：无 AMD 路径直接盲读 Intel 热 MSR 报 `-5 (-EIO)`。
- **P2（跨厂商安全门禁、PM/PBO 清晰度与 R11–R14 GUI ↔ CLI 1:1 差异）**：Intel 专属命令在 AMD 主机返回粗粒度 `-EIO` 甚至静默误报 `rc=0`（`oc-gate` 默认 `nvl`）、`perfbias` 存在跨厂商写 AMD `MSR 0x48` 隐患、`amd-pbo-*-read` 在 `0x00625700` 上仅列 `supported_firmware_version: "0x00625400"`、PM 表 Core Row 1 满载读 `1.85..2.33` 及已验真功耗/频率字未暴露、以及 R11–R14 遗留的 GUI ↔ CLI 1:1 差异（含 D06 `writePercoreCppcLive` 实机写入掩码缺陷）。

---

## 2. R15 根因实证与 Core + CLI + GUI 全链路修复

### 2.1 ASP2206（MPS `MP2857` @ `0x86`）输入遥测实证修复与 `setLoopOrPage(>1)` 守卫（`D04`）

#### 根因与 3 轮只读硬件实证（`dmesg` `1334 -> 1334`，Δ = `0`）

- **芯片识别**：EC-SMBus Port 1 地址 `0x86` 只读寄存器实测 `0x99 MFR_ID = 0x02`（MPS）、`0x9a MFR_MODEL = 0x57 0x28`（小端 **`0x2857` = MPS `MP2857`** 双环路 SVI3 控制器）、`0x20 VOUT_MODE = 0x18`（Linear16 `2^-8`）、`0x98 PMBUS_REVISION = 0x33`（PMBus 1.3）。
- **原版 ELF 与实机对比**：
  - ProArt X870E 未焊接外部 `IINSEN` 采样引脚，导致标准 PMBus **`0x89 READ_IIN = 0xe801`（`0.125 A`）** 与 **`0x97 READ_PIN = 0x0002`（`2.0 W`）** 在 212 W 输出负载下仍停留噪声底。
  - 原版 ELF `vrm2206`（构造 `0x3c004c`，`get_iin`/`get_iin2` `0x3c0d40`/`0x3c0ee0`，`get_pin`/`get_pin2` `0x3c0d80`/`0x3c0f20`）实际切至 **`PAGE = 0`** 读取 MPS 厂商估算寄存器 **`0x8e`（`MFR_READ_IIN_EST`）** 与 **`0x93`（`MFR_READ_PIN_EST`）**，但存在 `and eax, 0x7ff; cvtsi2sd` 缺陷（剥离了 PMBus Linear11 指数位），这也是 R12 空闲期看到 `35`/`7` 时误将 `0x8e` 当作温度寄存器的原因。
  - 在 212–214 W VCore + 15.5–16.0 W VSOC（总输出 `228–230 W`，`Vin = 12.250 V`）下完成 3 轮无写页只读采集（利用主板 EC 后台轮询自然捕获 `PAGE=0` 与 `PAGE=1`）：
    - **`PAGE = 0`**：**`0x8e = 0xe8a3`**（另测 `0xe8a4`）-> PMBus Linear11（`exp = -3`, `mant = 163 / 164`）= **`20.375 A` / `20.500 A`**（`20.375 A × 12.25 V = 249.6 W`）；**`0x93 = 0x181f`** -> PMBus Linear11（`exp = +3`, `mant = 31`）= **`248.0 W`**（与 `Vin × Iin_est` 偏差仅 `0.6%`，整机 VRM 效率 `228 W / 248 W = 91.9%`）。
    - **回溯验证 R12 空闲读数**：补回 Linear11 指数后，`0xe823`（`35 × 2^-3`）= **`4.375 A`**（`× 12.25 V = 53.6 W`），`0x1807`（`7 × 2^+3`）= **`56.0 W`**，空闲与满载 100% 吻合标准 Linear11，零魔数缩放。
    - **`PAGE = 1`**：`0x8e = 0x0000`、`0x93 = 0x0000`，证实 `0x8e`/`0x93` 为 Page 0 整芯片估算输入遥测。

#### 落地修复（[gui/core/r8_bus_vrm.h](../gui/core/r8_bus_vrm.h)、[gui/core/r8_bus_vrm.cpp](../gui/core/r8_bus_vrm.cpp)）

- **`SafeHardwareWrite`（默认实时模式）**：`readWord(0x89)` / `getIin()` 先切 `PAGE = 0` 读取 `0x8e` 并以 `r8DecodeLinear11(..., SafeHardwareWrite)` 解码，仅在 `0x8e` 返回 `-ENOTSUP`、`0x0000` 或 `0xffff` 时回退标准 `0x89`（真实总线错误如 `-EIO` 原样透传）；`readWord(0x97)` / `getPin()` 同理优先读取 `0x93` 并仅在缺失/全零/全一时回退 `0x97`；直接读取 `readWord(0x8e)` / `readWord(0x93)` 按 Linear11 解码（`0xffff -> 0.0`）。
- **`FaithfulElfReplay`**：100% 保持不动，逐比特复现原版 ELF `& 0x7ff` 行为。
- **`R8Vrm2206::setLoopOrPage(pageOrLoop)` 越界守卫**：对 `pageOrLoop > 1u` 直接返回 **`-EINVAL`**（0 次总线写入），防止 `vrmread-free --four-loop` 误切入 `PAGE = 2`（OCP/MFR 配置页）读取脏数据（`readOcp`/`disableOcp` 仍直接通过 `writeByte(addr_, 0x00u, 0x02u)` 访问）。

---

### 2.2 ASUS ProArt X870E EC Bank 4 `vrmread-ecram` 两阶段固件缺陷实证与 `±0.00 W` 模解包修复（`D04`）

#### ELF 1:1 核对与两阶段 EC 固件缺陷逐比特证明

- **原版 ELF 1:1 核对**：反汇编 `VRM_ECRAM`（`0x3c50e0` / `set_rail 0x3c5100` / `get_v 0x3c5120` / `get_i 0x3c5170` / `get_p 0x3c51c0` / `get_t 0x3c5210`）确认其直接按原始 BE16 读取 `EC[4,0x1d..0x1e]`，零位移、零缩放，我方 C++ 解码器（[gui/core/r84_s02a_board_vrm.cpp](../gui/core/r84_s02a_board_vrm.cpp)）不存在翻译错误；同时修正 R13 注释——反汇编 `MainWindow::on_actionVRM_triggered`（`0x90af98` `find("X870")`）证实原版 ELF 确实会在 X670/X870 主板上即使 `checkvrm() == 0x0e` 时也派发 `vrmread_free_ecram({0,1,2,3})`。
- **两阶段 EC 固件缺陷**：
  1. ASP2206 `0x96`（`READ_POUT`）高 5 位固定为 `0b00011`（`0x1800`，PMBus Linear11 `exp = +3`），而 10 位尾数 `m = raw & 0x3FF` 的真实物理刻度为 **Rail 0（VCore）`2.0 W/LSB`**、**Rail 1（VSOC）`0.5 W/LSB`**。
  2. **Stage 1（Linear11 误解码 `m << 3`）**：8051 EC 固件按通用 Linear11 计算 `m << 3`（`m * 8`），将 Rail 0 放大 **`4×`**、Rail 1 放大 **`16×`**，导致读数恒为 `8` 的整数倍。
  3. **Stage 2（8-bit 截断）**：EC 固件将 `(m << 3)` 截断为 8 位写入 **`EC[4,0x1d] = 0x00`**、**`EC[4,0x1e] = (uint8_t)((m << 3) & 0xFF)`**，进位在 EC 内部物理丢失；仅 5 位尾数（`m & 0x1F`）保留，故 **Rail 0 每 `64 W` 回绕一次**、**Rail 1 每 `16 W` 回绕一次**。

| 实机样本 | 轨 | 真实 ASP2206 功耗（`0x96` / 尾数 `m`） | `(m << 3)` 完整值 | 8-bit 截断 `(m << 3) & 0xFF` | EC Bank 4 实测 `0x1d 0x1e` | 模解包恢复结果 |
| --- | --- | --- | --- | ---: | --- | ---: |
| R13 空闲 | Rail0 | `50 W`（`0x1819`, `m=25`） | `200`（`0x00C8`） | `200` | `00 C8`（`200`） | `50.0 W` |
| R13 空闲 | Rail0 | `52 W`（`0x181A`, `m=26`） | `208`（`0x00D0`） | `208` | `00 D0`（`208`） | `52.0 W` |
| R14 满载 | Rail0 | `210 W`（`0x1869`, `m=105`） | `840`（`0x0348`） | `72`（`0x48`） | `00 48`（`72`） | `210.0 W` |
| R15 S1/S2 满载 | Rail0 | `212 W`（实抓 `0x186A`, `m=106`） | `848`（`0x0350`） | `80`（`0x50`） | `00 50`（`80`） | `212.0 W` |
| 9950X 实测 | Rail0 | `28+64k` / `26+64k W` | — | `112` / `104` | `00 70` / `00 68` | `mod 64 W` 精确对齐 |
| 9950X 实测 | Rail1 | `15.0 W`（`0x181E`, `m=30`） | `240`（`0x00F0`） | `240` | `00 F0`（`240`） | `15.0 W` |
| R14 / R15 S1 | Rail1 | `15.5 W`（`0x181F`, `m=31`） | `248`（`0x00F8`） | `248` | `00 F8`（`248`） | `15.5 W` |
| **R15 S2 (+1s)** | **Rail1** | **`16.0 W`（`0x1820`, `m=32`）** | **`256`（`0x0100`）** | **`0`（`0x00`）** | **`00 00`（整 Bank 4 仅 `0x18`/`0x1e` 变化）** | **`16.0 W`** |
| R13 空闲 | Rail1 | `16.5 W`（`0x1821`, `m=33`） | `264`（`0x0108`） | `8`（`0x08`） | `00 08`（`8`） | `16.5 W` |

*(注：10 组实机样本 0 残差逐比特吻合；全量 Bank 5 镜像 Bank 4，包括 `0xFF = 0x04`。)*

#### 落地修复（[gui/core/r84_s02a_board_vrm.h](../gui/core/r84_s02a_board_vrm.h)、[gui/core/r84_s02a_board_vrm.cpp](../gui/core/r84_s02a_board_vrm.cpp)、[cli/r9_d04_cmd.cpp](../cli/r9_d04_cmd.cpp)、[gui/r9_d04_board_vrm_widget.cpp](../gui/r9_d04_board_vrm_widget.cpp)）

- **精确模解包与未来 BIOS 保护**：为 `pollVrmEcramRail()` 与 `VrmReadFreeEcramView::poll()` 追加向后兼容尾参 `S02aExecMode mode = S02aExecMode::SafeHardwareWrite, bool asp2206PoutQuirk = false`。因 Bank 4 `Vout`（`0x1b..0x1c`, mV）与 `Iout`（`0x19..0x1a`, 整数 A）精确，`V * (I + 0.5)` 距真值始终在 `~1.25 W` 内（远小于 `±32 W` / `±8 W` 半周期）；在 `SafeHardwareWrite` + `asp2206PoutQuirk` + `rail <= 1` + `rawVout > 0` + `rawPout <= 0x00ff` + `(rawPout & 0x07) == 0` 条件下，按 `scaleDiv = 4 / 16`、`periodW = 64 / 16` 解出 `unwrappedW = baseW + k * periodW`，并施加 **`1.5 W` 未来 BIOS 修复守卫**（仅当 `|unwrappedW - viRefW| + 1.5 < |rawW - viRefW|` 才应用解包并打标 `"ASP2206-ECRAM-POUT-WRAP"`），在全部实机快照上实现 **`±0.00 W` 精确恢复**，同时若未来 BIOS 修正为真 `1 W/LSB` 亦不误判。
- **`FaithfulElfReplay` 与非 ASP2206 主板**：`FaithfulElfReplay` 原样保留原始 BE16 并仅记录 `"ASP2206-ECRAM-POUT-WRAP"` 标签；`asp2206PoutQuirk == false`（TR5/WRX90E/TRX50/X670 `0x14` 等）零改动。
- **只读检测接线**：CLI 与 GUI 均在 AMD PCI 主机上经 `R8EcArbitrationGuard` 只读探测 `0x86` `MFR_ID == 0x02`（`detectAsp2206ForEcram`，严格保留 `resumeError`，GUI 缓存于面板属性且零构造 I/O）；CLI JSON 增发 `"asp2206_ecram_pout_unwrap"` 与 `"quirks"`。

---

### 2.3 `vrmread-free` 默认 `"auto"` + `checkVrm()` 自动探测 + `-ENODEV` 未命中守卫（`D04` CLI + GUI）

- **根因**：[cli/r9_d04_cmd.cpp](../cli/r9_d04_cmd.cpp) 的 `vrmread-free` 此前硬编码 `--vrm-type` 默认值为 Intel Nova Lake **`"vrm3701"`（`0x0e76` @ `0x40`）** 且从不调用 `core::checkVrm()`，导致在 ProArt X870E（`EC-SMB P1 = [0x20, 0x86, 0xe0]`、无 `0x40`）上必然报 `-5 (-EIO)`；GUI `ModeVrmReadFree` 在 `checkVrm() == 0` 时亦静默回落至 `0x40`。
- **修复**：
  - CLI（[cli/r9_d04_cmd.cpp](../cli/r9_d04_cmd.cpp)）：默认 `--vrm-type` 改为 **`"auto"`**，新增 `--vrm-code`、`--mobo`、`--strix-halo`、`--nvl`；显式传入 `--models` 或非 `"auto"` `--vrm-type` 时跳过 `checkVrm()` 保持零额外 I/O；当 `checkVrm() == 0` 且未显式指定 `--vrm-addr`/`--addrs` 时直接返回 **`rc=3, -ENODEV`**（0 次盲探 `0x40`）；JSON 增发 `"vrm_code"` 与 `"models"`。
  - GUI（[gui/r9_d04_board_vrm_widget.cpp](../gui/r9_d04_board_vrm_widget.cpp)）：`ModeVrmReadFree` 在 `checkVrm() == 0` 时立即以 `-ENODEV` 状态横幅中止轮询（含重试场景亦永不滑落至 `0x40`）。

---

### 2.4 `vclamp` / `vclamp-monitor` AMD 自动识别、有界 Linux DMI 读取与跨厂商 `pf-monitor --live-msr`（`D04` & `D11`）

- **`r9-board-vrm vclamp`（`D04`）**：
  - CLI（[cli/r9_d04_cmd.cpp](../cli/r9_d04_cmd.cpp)）：新增 `--intel` 并在 `hw.acquire()` 前拦截 `--amd`+`--intel` / `--amd`+`--arl` / `--intel`+`--co-mitigator-mv` 冲突及未带 `--apply` 的写请求（保留 `r9_d04_cli_test.cpp:707` 钉死行为）；`hw.acquire()` 后未显式指定平台时调用 `isAmdPciHost()` 自动识别 AMD（`--dynamic` 自动设默认 `bank1_base = 0x12`），增发 `"is_amd_auto_detected"`。
  - GUI（[gui/r9_d04_board_vrm_widget.h](../gui/r9_d04_board_vrm_widget.h)、[gui/r9_d04_board_vrm_widget.cpp](../gui/r9_d04_board_vrm_widget.cpp)）：零构造 I/O，`readVClamp()`/`readVClampLiveTemp()` 通过 `isAmdHostFromContext()` 自动勾选 AMD 与 Bank 1 基址 `0x12`，同时尊重显式用户覆盖（`vclampAmdUserOverridden_`、`vclampBank1UserOverridden_`）。
- **`r9-ui-util vclamp-monitor`（`D11`）与有界 Linux DMI `board_name` 读取**：
  - 平台层（[gui/platform/linux_r9_devices.h](../gui/platform/linux_r9_devices.h)、[gui/platform/linux_r9_devices.cpp](../gui/platform/linux_r9_devices.cpp)）：新增有界 `readLinuxDmiBoardName(sysRoot = "/sys")`，依次尝试 `<sysRoot>/class/dmi/id/board_name` 与 `<sysRoot>/devices/virtual/dmi/id/board_name`（上限 256 B，裁剪 ASCII 空白，出错或非 Linux 返回 `""`）。
  - CLI（[cli/r9_d11_cmd.cpp](../cli/r9_d11_cmd.cpp)）与 GUI（[gui/r9_d11_ui_util_widget.h](../gui/r9_d11_ui_util_widget.h)、[gui/r9_d11_ui_util_widget.cpp](../gui/r9_d11_ui_util_widget.cpp)）：仅在**实时模式**（离线 `--capture` 严格零 DMI 触碰）下通过 PCI `0:0:0` / CPUID 自动识别 AMD 并由 DMI 自动填充 `board_product`（如 `"ProArt X870E-CREATOR WIFI"`，同步修复 X670 主板 `"670"` `1.11×` 规则），CLI 增发 `is_amd_auto_detected` 与 `board_product_source`（`cli`/`dmi`/`capture`/`none`）；GUI 保持零构造 I/O、跟踪 `vclampAmdUserSet_`/`vclampBoardUserSet_` 并新增 `Detect Host` 按钮（`d11VClampDetectHostBtn`）。
- **跨厂商 `r9-ui-util pf-monitor --live-msr`（`D11`）**：
  - 根因与 ELF 依据：原版 ELF `mainwindow2`（`0x91f4e0` / `0x9212fe`）按 `check_if_amd()` 分支，在 AMD 平台上完全绕过 Intel MSR `0x19C`/`0x1B1`/`0x198`；且 Rocky Linux 8.10（EL8 `4.18`）未对 Zen 5 绑定 `k10temp`（`/sys/class/hwmon` 仅有 `enp9s0` 与 `asus`）。
  - 核心与平台层（[gui/core/r84_s07_ui_util.h](../gui/core/r84_s07_ui_util.h)、[gui/core/r84_s07_ui_util.cpp](../gui/core/r84_s07_ui_util.cpp)、[gui/platform/linux_r9_devices.cpp](../gui/platform/linux_r9_devices.cpp)）：
    - 新增 `detectPfCpuVendor()`（CPUID leaf 0 -> PCI `0:0:0` 回退 -> 既有离线 mock 默认 `Intel`）与统一入口 `readPfLiveCpuTelemetry()`（分派 `Intel`、`Amd`、`Unsupported -> -ENODEV` 且 0 MSR 访问）。
    - 新增 `readAmdPfLiveTelemetry()`：对 AMD Zen 1–5 逐核读取 **`MSR 0xC0010293`**（Zen 5 `family == 0x1A` 按 12-bit `FID * 5 MHz`，Zen 1–4 按 `FID * 200 / DID MHz`），零触碰 `0x19C`/`0x1B1`/`0x198`；温度采用三级递进——**Tier 1（`"amd_smn_tctl"`）**经只读 PCI `0:0:0` SMN 窗口 **`0xE0`/`0xE4`** 读取 NBIO **`THM_TCON_CUR_TMP`（`0x00059800`）**（哨兵值单次 `0xB8`/`0xBC` 回退，按 `((raw >> 21) & 0x7FF) * 0.125 - ((raw & (1 << 19)) ? 49.0 : 0.0)` 解码，EL8 `4.18` 无 `k10temp` 亦可直接获取实机 Tctl）-> **Tier 2（`"linux_k10temp"`）**经共享有界 `readLinuxK10TempC()` 扫描 `/sys/class/hwmon/hwmon*`（优选 `Tccd*`，回退 `temp1_input`）-> **Tier 3（`"unavailable"`）**优雅降级（`rc = 0, tempAvailable = false`，保留有效频率输出）。
  - CLI & GUI 同步接线：CLI 保持既有 JSON 键兼容并增发 `cpu_vendor`、`freq_source`、`temp_source`、`temp_available`、`is_zen5`；GUI 将复选框文案改为 `"Read Live CPU MSR/Telemetry"`（保留 `objectName` `"d11PfUseLiveMsrCheck"` 不变）并在异常时干净停止 `pfTimer_`。

---

### 2.5 全域跨厂商 `GenuineIntel` 实时安全守卫（`r8RequireIntelCpu` / `r9RequireIntelLiveHost`）

#### 共享守卫与分层部署原则

- 在 [gui/core/r8_hw_transport.h](../gui/core/r8_hw_transport.h) 新增内联 `r8RequireIntelCpu(R8LowLevelBus &, std::string *vendorOut)`，在 [gui/core/r9_live_transport.h](../gui/core/r9_live_transport.h) 新增捆绑封装 `r9RequireIntelLiveHost(const R9LiveTransportBundle &, std::string *vendorOut)`：查询 CPUID leaf `0`，对 `GenuineIntel` 以及未实现/未填充 CPUID 的既有离线测试 mock 返回 `0`，对任意非 Intel x86 宿主机（如 `AuthenticAMD`、`HygonGenuine`）立即返回 **`-ENODEV`（`-19`）** 且 **0 次 MSR/MMIO/PCI/IO/EC/SMBus/VRM 访问**。
- **纵深防御铁律**：CLI 参数校验、离线 `--capture` 与 `--apply` 门禁严格置于 `hw.acquire()` 之前，实时守卫紧跟 `hw.acquire()`；GUI 绝不在构造函数中调用守卫（守住构造期 `0` 硬件 I/O 不变量），写入路径在确认弹窗之后执行（取消弹窗维持 `-ECANCELED` 且 0 I/O），轮询定时器遇到 `-ENODEV` 自动停止；Core 入口同步加装 `r8RequireIntelCpu` 兜底。

#### 10 域守卫覆盖矩阵与豁免边界

| 域 | 守护范围（Core + CLI + GUI） | 消除的 AMD 跨厂商隐患 | 显式保留豁免 / 离线路径 |
| --- | --- | --- | --- |
| **D01** | `r9-nvl-mb3-i2c`、`r9-nvl-mb3-ecsmb` 全部 5 项实时子命令；显式 `r9-dram-rgb --bus nvl-i2c` | 盲探 Nova Lake I2C PCI/MMIO 与 EC-SMBus | `dram-rgb` auto/AMD FCH-SMB、`mount-compass`、`force-sensor`、`gpt-mb`、离线 `--capture` |
| **D03** | `ocmb-read`/`ocmb-write`/`biosmb-read`/`biosmb-write`（`r84_s01_rw_debug.cpp` + CLI + GUI） | 盲访问 Intel `MSR 0x150`/`0x607`/`0x608` 与 GNR PCI | 原始 `msr`/`io`/`pci`/`mem`/`ecram` 调试原语保持跨厂商 |
| **D04** | `adl-mb`、`arl-mb`、`nvl-mb`（含 `--tuners`/`--vrm-module`/`--vzedc`/`.vro`）、显式 `vrm3701`/`vrm3701-nvl`（`0x0e75`/`0x0e76`）、GUI 显式 `0x17` `asusvrm` | 盲探 Intel EC/VRM/NVL-I2C | AMD/通用 `vrmread`/`vrmread-am5`/`vrmread-free`/`vrmread-ecram`/`asusvrm`/`vclamp`/`fan-*` |
| **D05** | `peci` 全部 7 项实时操作、`fivr` `refresh`/`apply`（CLI + GUI） | 盲访问 Intel PECI 与 FIVR EC Bank 1 | `ecsmb`、`pchsmb`、`nct-sio`、`get-ac-ll`、`r9-flashec` H01、离线编码/解码 |
| **D07** | 12 项实时 CLI 子命令（含 `profile-save --live` 杜绝静默写 6386 B 全零假文件及 `w790-w890-z790` 9 项实时操作）、23 项 GUI 实时动作、Core `r84_s04a_intel_ctl.cpp` + `r8_intel_gaps.cpp` | 盲读写 Intel `MSR 0x150/0x196/0x1AD/0x620/0x650`、MCHBAR `0xfed10000` 及误创配置 | **`launch-audit --live` 豁免**（`is_amd` 时跳过 Intel PCI `0:4:0` DPTF 探测）；离线 `--capture`/`--lvr-only`/目录 |
| **D08** | 全部 11 项 Intel 专属实时 CLI 子命令（`adl/arl/gnr/nvl-xoc`、`pm0/2/3`、**`perfbias`**、**`hgs`**、`perf-metrics`、`hedt-tools` 实时与 `launch-audit` AMD 自动检测）、GUI 集中守卫（含 `onNvlRefreshVcore` 及自动停表）、Core `r84_s04b_xoc_pm_tools.cpp` | **[P0 跨厂商高危]** `perfbias --family intel --apply` 曾写入 **`MSR 0x48`（`IA32_SPEC_CTRL`）**——该 MSR 在 AMD Zen 5 上同样存在，可能导致静默破坏 Spectre 缓解位；消除 `hgs` `-EIO` | **`arc-oc`（及 D02 `r9-arc-monitor`）100% 豁免**（Intel Arc 独显可插在 AMD 主机上）；离线报告/配置 |
| **D09** | 全部 9 项 CLI 子命令（10 处实时获取点）、12 项 GUI 实时槽（`requireLiveBus()` + `computeDieSenseProposal()` + 自动停 `traceTimer_`）、19 项 Core `r84_s05_octvb_vf.cpp` 入口 | 根治 **`oc-gate` 默认 `nvl` 在 AMD 上静默误报 `rc=0, ok:true, opened:true`**（读 AMD `0:0:0+0xE8 == 0`）及 `--gen arl` `-EIO` | 离线 `--capture`、`--vf-points`、GUI 离线 DieSense 计算 |
| **D10** | `dimm-flex` 实时（CLI + GUI）与 `dram-tuners` 实时 `--msr`/显式 `--mchbar`/`--resolve-mchbar`（CLI；`memtime` 已于 R13 加固） | 盲访问 Intel EC Bank 1 `0xC1/0xC6/0xC7` 与 MRC MSR/MCHBAR | AMD `spd`/`pmic`/`memtime`/`ckd`/`rcd`、离线 CSV/`--capture` |
| **D11** | `intel-temp-freq` 与 Intel `affinity-oc`（`intel-adl`/`intel-spr`），覆盖 Core（`readIntelTjTemp`/`readIntelAvgMinMaxFreq`/`readIntelAvgFreq`/`R84AffinityThread2Model::executeSync`）、CLI、GUI | 盲读写 `MSR 0x19C`/`0x198`/`0x150` 与 SPR PCI `8086:3252` | 跨厂商 `pf-monitor --live-msr`、AMD `affinity-oc --platform amd-tr5`、`vclamp-monitor`、`affinity-list` |
| **D12** | `intelvf`、`hedt-query`（`--mode read-and-set --apply` 与 `--mode check-bios --live-ec`）、`intel-client`（`!cfg.isAmd`），覆盖 Core `r84_s08_s09_db_bt.cpp`、CLI、GUI | 盲写 Intel `MSR 0x1AD/0x650/0x150` 与 EC Bank 4/1 | 离线 DB/CSV/`--plot-only`、`r9-bt-remote` |

---

### 2.6 R11–R14 GUI ↔ CLI 1:1 差异全量收口（D04 / D05 / D06 / D10 / `gui/main.cpp`）

- **D06 `r9-amd-oc`（[gui/r9_d06_amd_oc_widget.h](../gui/r9_d06_amd_oc_widget.h)、[gui/r9_d06_amd_oc_widget.cpp](../gui/r9_d06_amd_oc_widget.cpp)、[cli/r9_d06_cmd.cpp](../cli/r9_d06_cmd.cpp)）**：
  - **G3 [P0 实机写入缺陷] `writePercoreCppcLive()` 选择性 `has*` 掩码 + `Use Target MHz -> MaxPerf` 修复**：此前 GUI 硬编码全 4 个 `has* = true`，且 `readPercoreCppcLive()` 会自动把当前频率回填到 `cppcTargetMhzSpin_`，而 `core::writePercoreCppc()` 对 `freqMhz > 0` 优先于 `maxPerf`，导致用户在 GUI 中直接修改 `MaxPerf` 时被静默覆盖、单改 `EPP` 亦会重算并重写 `MaxPerf`。现新增 4 枚独立复选框（`Update MaxPerf` / `Update NomPerf` / `Update DesPerf` / `Update EPP`）及默认不勾选的 `Use Target MHz -> MaxPerf`，仅当勾选 `Update MaxPerf` 且勾选 `Use Target MHz` 时才下发非零 `freqMhz`；全未勾选或 `0 MHz` 在确认弹窗前即返回 `-EINVAL`（0 次 MSR 写入），与 CLI `has*` 1:1 锁步。
  - **G4 [P1] `clkstretch` 实时多窗口增量 `APERF`/`MPERF` 采样**：GUI 补齐 `CPU (0..511)`、`Samples (1..100，默认 20)`、`Interval (0..500 ms，默认 15)` 与 `Sample Live` 按钮（`sampleClkStretchLive()`），1:1 复刻 CLI 的 `P0 0xC0010064` 参考、`0xC0010293` 预检、回绕安全连续增量 `0xE7`/`0xE8`、`dMperf == 0` 静态计数器守卫与 Zen 5 识别（零构造 I/O）。
  - **G5 [P1 深层 AM5/TR5 总线缺陷] `tr5-fallback` AMD FCH-SMB 路由修复（CLI + GUI）**：修复 CLI（`runTr5Fallback`）与 GUI（`applyTr5FirstLive`/`Second`/`Bclk`）此前误将 `fchSmb` 路由至 Intel `bundle.mbSmb`（`0xefa0`）的深层缺陷，统一改为 `bundle.amdFchSmb -> core::ensureAmdFchSmb(bundle)`（仅非 AMD 主机允许回退 `mbSmb`，实机 AMD 缺失 FCH-SMB 时以 `-ENODEV` 退出且 0 次访问 `0xefa0`；EC 专有操作不再强依赖 `mbSmb`；CLI 增发 `resolved_fch_bus`；GUI 取消 BCLK 弹窗保持 0 I/O）。
  - **G6 [P1] D06 `Detect` 拓扑/双 X3D 行、离线 `--zen5` 与独立 `Flush X3D Cache`**：`probePlatformLive()` 接入 `readLinuxCpuTopology("/sys/devices/system/cpu", ...)`（附带可测根路径钩子）并在 `detectTable_` 持久化新增 5 行（`granite_sku_match`、`L3 per CCD`、`Total L3 (MiB)`、`is_x3d`、`is_dual_x3d`，总计 14 行）；Tab 4 `percore-cppc` 与 Tab 9 `amdvf` 新增独立离线 `Zen 5 / Granite (--zen5)` 复选框；Tab 3 `cpufunctions` 新增独立 `Flush X3D Cache` 控件（默认 `recommendedFlushCacheX3dWords()`：`26000000` / 双 X3D `33554432`）并同步至 `GuiLiveBusAmdSmuAdapter`。
- **D10 `r9-ddr5-mem` 与 `UmcPanel`（[gui/r9_d10_ddr5_mem_widget.h](../gui/r9_d10_ddr5_mem_widget.h)、[gui/r9_d10_ddr5_mem_widget.cpp](../gui/r9_d10_ddr5_mem_widget.cpp)、[cli/r9_d10_cmd.cpp](../cli/r9_d10_cmd.cpp)、[gui/umcpanel.cpp](../gui/umcpanel.cpp)）**：
  - **G7 [P1] EXPO 1.1（`0x11`）标签与逐档案明细（CLI + GUI 1:1）**：D10 GUI 补齐 `"Rev 0x10 (1.0)"`/`"Rev 0x11 (1.1)"`、CRC、配置/特性字节及逐档案电压/10 项主时序/8 项 `Stored enhanced` 时序行；D10 CLI `serializeSpdSnapshot()` 补齐 `revision_label`、`error`、`configuration_raw`、`features_raw`、`enhanced_timings_decoded` 及逐档案 `offset`、`values[]`、`enhanced_timings_enabled: null`、`stored_enhanced_timings[]`（与 `octool-cli spd-read` 1:1）。
  - **G8 [P1] D10 GUI `pmic-read --addr auto` 多 DIMM 读取**：`Auto` 探测到多条 PMIC（如 `0x92` + `0x96`）时对全部在位地址依次读取配置与 5 ms ADC 稳定遥测，存入 `lastPmicReadings()` 并在 `d10PmicTable` 按 `[0x92]`/`[0x96]` 全量呈现。
  - **G9 [P1] D10 `Memtime` UMC Bank/刷新槽选择器与 `UmcPanel` `0xFFFFFFFF` 标签**：GUI `Memtime` 新增 `UMC Bank (Auto / 0..22)` 与 `Refresh Slot (Auto / 0..15)`（对齐 CLI `--bank`/`--refresh-slot`）；遗留 `UmcPanel` 将 R13 `v.unmapped == true`（`0xFFFFFFFF`、`-ENODATA`）清晰渲染为 `0xffffffff` + `"Unmapped (0xffffffff)"`（区分真正缺失寄存器 `"Missing register"`）。
- **D04 / D05 / 顶层收口**：
  - **D04（G10–G12）**：`asusvrm` 补齐 AMD PCI 自动识别与 `checkVrm()` 自动探测（尊重显式用户覆盖，零构造 I/O）；CLI（`vrmread`/`vrmread-am5`/`vrmread-free`/`vrmread-ecram`）与 GUI Monitor 补齐 `--mode safe|replay` / `vrmExecModeCombo` 与 `execution_mode`；Fan 页新增 `Read All 7 Channels` 按钮（对齐 CLI `fan-read --all`）。
  - **D05 & `gui/main.cpp`（Slice E）**：[gui/r9_d05_board_eng_widget.cpp](../gui/r9_d05_board_eng_widget.cpp) `nct-sio` 选项标签补全 `/14E8` 并在 `resultsTable_` 输出解析后的 `amd_quirk` 行；[gui/main.cpp](../gui/main.cpp) 将陈旧的预 R9 简介替换为准确的 13 域 / 27 面板 GUI + CLI 套件说明；[gui/tests/regression.cpp](../gui/tests/regression.cpp) 新增 Zen 5 `1Ah/44h`（`0x00b40f40`、SVI3 9-bit `1270 mV`）`PstatesPanel` 回归。

---

### 2.7 Granite Ridge `0x00620205` 实机标定 PM 视图、`amd-pbo` `0x00625700` JSON 与 `AmdTuningPanel` G1/G2 对齐

- **Granite Ridge `0x00620205` 实机标定并行视图（[gui/core/amd_pm.h](../gui/core/amd_pm.h)、[gui/core/amd_pm.cpp](../gui/core/amd_pm.cpp)、[gui/amdpmpanel.cpp](../gui/amdpmpanel.cpp)）**：
  - 零破坏既有黄金测试与 R7/R8 划分：`AmdPmSnapshot::fields` 严格保持 `56` 项（`fields[41..55]` 不动），`original*` 留空，`r8_amd_gaps` `41/19/241` 划分不动，全部递归诚实标志位维持 `false`，`parseAmdPmCapture()` 严格由 `raw_hex` 重算。
  - 新增仅对精确 `0x00620205` 填充的并行向量 `AmdPmSnapshot::graniteLiveCalibrated`（共 **11 字**：`granite_live_power` 组 `W20..W26` + `W277` 单位 `"W"`、`granite_live_clock` 组 `W113..W115` 单位 `"MHz"`；`0x00620105` 为空、Shimada 不输出），顶层 JSON 输出 `granite_live_calibrated` 与 `granite_live_calibrated_reference: "live-9950x3d2-0x00620205-smu-0x00625700"`；GUI `AmdPmPanel` 在 **`pmView` 索引 `17`** 追加 `"Granite Ridge live-calibrated telemetry"`（`0..16` 不动），并取消硬编码 `"98.84.0"` 使实机 `0x00625700` 动态显示 `Granite Ridge SMU 98.87.0 (0x00625700)`。
  - **Core Row 1（`0x04F4`）显式告警**：保留黄金测试钉死的 `name: "Core voltage model (averaged)"`、`unit: "V"`、`unit_evidence: "granite-mp5-98.84.0-static"` 且无 `producer_*` 键，同步增发 `"voltage_model": true, "measured_voltage": false, "freshness_verified": false, "setting_readback_verified": false`；GUI 显示专属状态 `"Voltage model; not measured VCore (98.84.0 static axis; live 98.87.0 may read >1.6)"` 与悬停提示（详见 [Granite Ridge PM 文档](amd-granite-pm.md) R15 附录及 `W27..W38` / `W265` 有意保持未映射的满载反证）。
- **`amd-pbo` `0x00625700` JSON 清晰化与 `AmdTuningPanel` G1/G2 对齐（[gui/core/amd_pbo.h](../gui/core/amd_pbo.h)、[gui/core/amd_pbo.cpp](../gui/core/amd_pbo.cpp)、[cli/commands.cpp](../cli/commands.cpp)、[gui/platformpanels.h](../gui/platformpanels.h)、[gui/platformpanels.cpp](../gui/platformpanels.cpp)）**：
  - 新增 `amdGraniteWriteSmuVersion`（`0x00625400u`）、`amdGraniteReadSmuVersions()`（`{0x00625400u, 0x00625700u}`）与 `isSupportedGraniteWriteSmuVersion()`；CLI 完整保留既有 `"supported_firmware_version": "0x00625400"`，增发 `"write_supported_firmware_version"` 与 `"read_supported_firmware_versions"`（`["0x00625400","0x00625700"]`）并澄清 `detail` 为 `"read-only SMU 98.84.0 / 98.87.0; writes strictly SMU 98.84.0 only"`（`parse()` 顶层命令表与 `--emit == 1780` 报告数不动）。
  - `AmdTuningPanel` **G1**：在 `GraniteRidge` 配置下启用 `smuProbe`、保持 `smuSend` 禁用、填充只读操作码 `2`（GetSmuVersion）/`1`（TestMessage）/`5`（GetTableVersion）并新增 `Read (read-only)`（`smuRead`）调用 `readSmu()`。
  - `AmdTuningPanel` **G2**：`readCurveShaper`/`readPboCapabilities`/`readPboFmax`/`readPboScalar` 按 `0x00625400u` 门控可写状态（Granite Scalar 新增 `Write available` 行，`readPboFmax()` 保留 `"requires SMU 98.84.0"` 报错文案），全部 6 条 Granite 写槽（`applyCurveShaper`/`applyAllCoreCurve`/`applyPboFmax`/`applyPboLimit`/`applyOcMode`/`applyPboScalar`）在确认弹窗前先执行 `isSupportedGraniteWriteSmuVersion()` 拦截。

---

## 3. 安全红线与本地 / CI / 实机验证边界

- **未触碰红线**：[port/abi/octool_hwio_abi.h](../port/abi/octool_hwio_abi.h)、[port/hal/octool_hwio.c](../port/hal/octool_hwio.c)、[port/hal/octool_hwio.h](../port/hal/octool_hwio.h) 及内核模块 [port/kmod/octool_hwio.c](../port/kmod/octool_hwio.c) **100% 零改动**；`cli/commands.cpp::parse()` 顶层命令表未变（`--emit == 1780`）；H01 `FlashEC` `-EPERM`、Granite `0x00625700` 全部 6 条写路径 `-ENOTSUP` 及全部递归诚实标志位 `false` 保持不变；全部 GUI 控件维持零构造硬件 I/O 不变量。
- **本地已验证（R15 Wave 1 全切片）**：
  - **静态 Clang 23.1.7（`-std=c++11 -O2 -Wall -Wextra -Werror -UNDEBUG -static`）**：全部受影响核心与 CLI 单测 100% PASS，包括 `r8_bus_vrm_core_test`（11 组）、`r84_s01_core_test`（10 组）、`r84_s02a_core_test`（10 套件）、`r84_s03_core_test`（10 组）、`r84_s04a_core_test`（10 组）、`r8_intel_gaps_core_test`（117/117）、`r84_s04b_core_test`（13 组）、`r84_s05_core_test`（8 组）、`r84_s06_core_test`（8 组 / 752 断言）、`r84_s07_core_test`（10 组 / 732 断言）、`r84_s08_s09_core_test`（11 组 / 621 断言）、`amd_pm_core_test`（43 组）、`amd_granite_pm_core_test`（22 组）、`amd_pm_native_core_test`（11 组）、`r8_amd_gaps_core_test`（7 组）、`pstates_core_test`（19 组）、`spd_core_test`（62 组）、`memory_core_test`（18 组）、`amd_granite_{controls,fmax,scalar,curve,shaper}_core_test`、`r7_x870e_{b,c,platform}_core_test`、`r9_d01/d03/d04/d05/d06/d07/d08/d09/d10/d11/d12_cli_test` 及 `cli_test`（98 场景组、精确 `--emit == 1780` 份报告）。
  - **专项变异验证**：跨全部 10 个 R15 开发切片累计 **60/60 项变异全部击杀**（临时破坏各新增守卫/解包/自动探测/映射逻辑 -> 对应单测必败 -> 恢复完好树 100% 复绿）。
  - **Linux x86_64 `zig c++` 严格交叉编译（`-target x86_64-linux-gnu.2.28 -std=c++11 -O2 -Wall -Wextra -Werror -DQT_DISABLE_DEPRECATED_BEFORE=0x050C00` 对接 EL8 Qt 5.12 头文件）**：全部新增/修改的核心、CLI、GUI 与测试编译单元 0 告警、0 错误通过；D06 与 D10 Qt5 行为桩运行测试全部通过（各 `12/12` 槽及 `umcpanel_rt_test`）。
  - **仓库策略与 Python 门禁**：`analysis/tools/check-r7-coverage.py --check`（521/144/87）、`port/ci/validate-local.py`（确定性源码包与链接/ABI 锁定校验）、`port/tests/test_amd_pbo_core.py` 与 `port/tests/test_pstate_core.py` 均通过。
- **未运行，等 CI**：
  - Linux 原生 Qt5 无头 GUI 回归运行（`gui/tests/regression.cpp` 与 `r9_d01..d13_gui_test`）— **未运行，等 CI**。
  - Linux 原生 `cli/test_process.py` / `cli/test_r7_platforms.py`（`sched_setaffinity` 进程包装器）、ASan/UBSan + `cppcheck` 静态/模糊测试、以及 11 发行版 RPM/DEB 打包与 Kbuild/QEMU 矩阵 — **未运行，等 CI**。
  - `v2.0.1-r15` 物理 9950X3D2 + ProArt X870E 实机复测（复验 ASP2206 `0x8e`/`0x93` 输入电流/功耗、`vrmread-ecram` 精确解包、`vrmread-free` 自动探测、`vclamp`/`vclamp-monitor` 自动 AMD 与 DMI `board_name`、跨厂商 `pf-monitor --live-msr` 及 AMD 主机 Intel 专属命令 `-ENODEV` 零硬件访问拦截）— **未运行，等 CI**。

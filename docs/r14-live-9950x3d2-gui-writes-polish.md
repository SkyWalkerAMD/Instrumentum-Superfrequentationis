# R14 物理机 9950X3D2 + X870E 桌面 GUI 验收、PM 表实机交叉标定、安全可逆写入验证与收口修复（2027-01-02）

## 1. 验收基线与实机环境

在 `v2.0.1-r13` 完成 6 条实机只读修复并发布 EL8 安装包后，R14 于 **2027-01-02（Asia/Tokyo JST）** 在 **物理 AMD Ryzen 9 9950X3D2（Granite Ridge 双 3D V-Cache `1Ah/44h`，`96 MiB × 2 = 192 MiB L3`）+ ASUS ProArt X870E-CREATOR WIFI（BIOS `2604`，Rocky Linux 8.10 `4.18.0-553.el8_10`）** 完成了三阶段实机验收（接续 [R13 实测诊断与六主线修复记录](r13-live-9950x3d2-fixes.md)），并针对实测暴露的细节完成了四条代码与 CI 门禁收口修复：

- **实机运行基线**：手动超频全核固定 `5500 MHz`，BIOS 关闭 SMT（`16` 在线逻辑核心 `0-15`，`CCD0 = 0..7`、`CCD1 = 8..15`），`C0 ~100% / CC6 = 0%`，DDR5-6400（`FCLK 2100 / UCLK 1600 / MCLK 3200 MHz`）；SMU **`0x00625700`（`98.87.0`）**，PM 表 **`0x00620205`（`2452 B` / `613 dwords`）**；主 VRM 为 **ASP2206（`0x0e` @ `0x86`）**，SIO 为 Nuvoton HWM `0x0290`/`0x0295`；内核模块 `octool_hwio`（`/dev/mydev`）已加载。
- **实机验收总结果**：**Part 1（EL8 桌面 GUI RPM 验收）**、**Part 2（`0x00620205` 三状态 PM 表交叉标定）** 与 **Part 3（`W1–W5` 严格安全可逆写-回读-恢复验证）** **100% 全部 PASS**，全过程 **`dmesg` 增量 = `0`（`1387 -> 1387`）**，零内核 WARNING、零 oops、零硬件异常。

---

## 2. Part 1 — Rocky Linux 8.10 物理机 `octool-2.0.1-1.el8.x86_64.rpm` 桌面 GUI 验收（PASS）

- **安装包校验与安装**：
  - 安装包 `octool-2.0.1-1.el8.x86_64.rpm`（`19,167,532` 字节，`v2.0.1-r13` 产物），SHA-256 `ada74ef376042ac561a89af0bc74c3f4f88bc48ebfb7a1349da6e8fd97740646` 本地及目标机 `/mnt/octool-2.0.1-1.el8.x86_64.rpm` 与 `SHA256SUMS.txt` 完全一致。
  - `dnf install -y /mnt/octool-2.0.1-1.el8.x86_64.rpm` 返回 `0`（自动安装 11 项标准 EL8 图形依赖：`dejavu-sans-fonts`、`libxkbcommon-x11`、`llvm-libs`、`mesa-dri-drivers`、`mesa-filesystem`、`xcb-util*`、`xorg-x11-server-Xwayland`）。
- **动态库、Polkit 策略与 `--diagnose`**：
  - `ldd /opt/octool/bin/octool-real`：**`0` 缺失共享库**（`MISSING_LIBS=0`）。
  - Polkit 策略已正确部署：`/usr/share/polkit-1/actions/com.octool.hwio.policy`（`735` B，`auth_admin`，`exec.path=/opt/octool/bin/octool-hwio-helper`）。
  - `/usr/bin/octool --diagnose` 与 `/opt/octool/bin/octool-real --diagnose` 均返回 `0`：`version: "2.0.1"`、`cpu_model: "AMD Ryzen 9 9950X3D2 16-Core Processor"`、`online_cpus: 16`、`affinity_error: 0`、`module_loaded: true`、`helper_installed: true`。
- **实机无头 GUI 渲染与 22 张截图视觉核验**：
  - 目标机未安装 `Xvfb`/`xvfb-run`；以 `QT_QPA_PLATFORM=offscreen` + 内建 `OCTOOL_SMOKE_SCREENSHOT` 运行 `/opt/octool/bin/octool-real`（`timeout 8`，无崩溃/无段错误，`RC=124`），完整输出 **22 张实机 PNG 截图**（覆盖全部 **11 个顶层标签页** + 10 个 Intel 子页 + AMD PM 子页）。
  - 人工视觉检查确认：DejaVu Sans 字体渲染清晰、9950X3D2 系统概览显示准确、R8/R9 面板干净绑定 `/dev/mydev` 与 EC-SMBus 且启动期严格执行零寄存器访问（`No register access has been performed`）。
- **内核健康**：`dmesg` `1387 -> 1387`（**增量 = `0`**）。

---

## 3. Part 2 — Granite Ridge `0x00620205`（2452 B / 613 Dwords）三状态 PM 表交叉标定（PASS）

在全核手动超频 `5500 MHz`、SMT 关（16 核）、`C0 ~100% / CC6 = 0%`、DDR5-6400 状态下执行 3 组同步 ~`0.63 s` 采样：**`Idle`**、**`1C`（绑定 CPU `0`）**、**`4C`（绑定 CPU `0,1,8,9`，横跨 CCD0 与 CCD1）**，并以独立物理传感器 **`ASP2206`（`vrmread-am5`）**、**`nct-sio`（`TSI0_TEMP`）**、**`MSR 0xC0010293`（`amdvf --op live-msr` / `clkstretch`）** 与 **`amd-pbo-fmax-read`** 交叉标定（全程 `dmesg` 增量 = `0`）。精简附录同步归档于 [Granite Ridge PM 文档](amd-granite-pm.md)。

### 3.1 Common 区域未映射功耗块（`W20..W26`）与其他已标定字

`W20..W26`（`0x0050..0x0068`）为 Shimada `0x60..0x78` 严格 `-0x10` 偏移的 Granite Ridge 对应块：

| Word 索引 | 字节偏移 | 实测 `Idle -> 1C -> 4C` | 交叉标定结论 |
| --- | --- | --- | --- |
| `W20` | `0x0050` | `50.42 -> 60.65 -> 70.08 W` | 与已映射 `W51`（`SVI ch0 power`）逐比特（`u32`）完全一致 -> **CPU / `VDDCR_VDD` Power** |
| `W21` | `0x0054` | `16.70 -> 16.73 -> 16.73 W` | 与已映射 `W56`（`SVI ch1 power`）逐比特（`u32`）完全一致 -> **SoC / `VDDCR_SOC` Power**（吻合 `ASP2206` VSOC `17 W`） |
| `W22` | `0x0058` | `7.17 -> 7.21 -> 7.26 W` | 与已映射 `W61`（`SVI ch2 power`）逐比特（`u32`）完全一致 -> **Misc / `VDD_MISC` Power** |
| `W23` / `W24` / `W25` | `0x005c` / `0x0060` / `0x0064` | `4.25 W` / `1.0 W` / `1.0 W` | Mem/VDDIO（`W23`）、1.8V（`W24`）、ROC（`W25`） |
| **`W26`** | **`0x0068`** | **`80.45 -> 90.84 -> 100.31 W`** | **Socket PPT / Package Power**：等于 `sum(W20..W25)`（`80.54 / 90.84 / 100.32 W`，差 `< 0.08 W`），并与已映射 `W3 (0x000c)` PPT consumer mean（`80.41 -> 90.82 -> 100.28 W`）吻合在 `< 0.05 W` 内 |
| `W277` | `0x0454` | `80.38 -> 90.25 -> 99.51 W` | 平滑滤波后的 Socket PPT（爬坡滞后约 `0.6–0.8 W`） |
| `W113`/`W125`、`W114`/`W126`、`W115`/`W127` | `0x01c4`/`0x01f4` .. `0x01cc`/`0x01fc` | `2100.0` / `1600.0` / `3200.0 MHz` | **FCLK**（`2100 MHz`）、**UCLK**（`1600 MHz`）、**MCLK**（`3200 MHz` = DDR5-6400） |
| `W27..W38` | `0x006c..0x0098` | `5.650 GHz` | **Fmax 上限**（吻合 `amd-pbo-fmax-read 5650 MHz`） |
| `W265` | `0x0424` | `5.500 GHz` | **手动超频目标频率**（`5500 MHz`） |
| `W106` / `W278` | `0x01a8` / `0x0458` | `32.47->32.76->33.09 °C` / `36.00->36.30->36.66 °C` | IOD/SoC 温度传感器（恒定 `+3.54 °C` 差值） |
| `W212` | `0x0350` | `1213 -> 15964 -> 13450` | 封装活动计数器 |

- **平均窗口交叉核对**：PM 表对上一次传输（`cmd 3`）至今的 SMU 间隔取均值；`4C` 突发期间，采样峰值 `W64`（`SVI ch0 peak current`）捕获到 **`83.5 A`**，与同瞬间 `ASP2206` VCore 瞬时读数（`81.5 A / 100 W`）高度一致。

### 3.2 Core 数组（`18 × 16 @ 0x04b4`）与 1:1 槽位映射实证

- **1:1 OS CPU -> PM Core Slot 映射实机验真**（16 核 SMT 关）：`1C`（CPU `0`）仅点亮 **slot `0`**；`4C`（CPU `0,1,8,9`）仅点亮 **slots `0,1,8,9`**，确认 `CCD0 = 0..7`、`CCD1 = 8..15`。
- **Row 0（`0x04b4`，Core Power W）**：16 核求和 `51.99 -> 61.79 -> 70.17 W` 紧跟 `SVI0` VCore（`50.42 -> 60.65 -> 70.08 W`，`4C` 误差仅 `0.09 W` / `0.13%`）；`1C` slot `0` 由 `3.05 -> 12.53 W`；`4C` slots `0,1,8,9` 为 `[8.62, 7.08, 7.31, 7.30] W`。
- **Row 1（`0x04f4`，非实测伏特确认）**：既有静态标签为 `"Core voltage model (averaged)"`（`unit: "V"`），但实机读数为 **`1.60..2.04`**（绝非物理 VCore `~1.25 V`），且与 Row 10（`Core request policy B`）及 `lscpu MAXMHZ` 负相关，实机确认了 [字段语义文档](amd-granite-semantics.md) 与 `amd_pm.cpp` 中“该项非物理轨电压”的边界告警。
- **Row 2（`0x0534`，Core Temp °C）**：`1C` slot `0` 由 `27.99 -> 51.61 °C`（`+23.6 °C`）；`4C` slots `0,1,8,9` 为 `[41.84, 37.70, 40.50, 38.82] °C`，与 `W11`（`36.07 -> 53.30 -> 46.19 °C`）及 `nct-sio` `TSI0_TEMP`（`36 -> 57 -> 57 °C`）同步跟踪（注：EL8 `4.18` 内核 `k10temp` 未绑定 Granite Ridge，`/sys/class/hwmon` 未暴露 CPU 温度节点）。
- **Row 4（`0x05b4`，Core Effective Freq GHz）**：16 核读数 `5.5004 -> 5.5075 GHz`，吻合 `MSR 0xC0010293` / `amdvf live-msr`（`5500 MHz`）与 `clkstretch`（`5499.835 MHz`）；因手动超频且 `C0=100% / CC6=0%`，空闲期保持 `5.5 GHz`。
- **Row 12（`0x07b4`，Core Counter Rate B = 核活动度 / UOPs）**：空闲全核 `~1089` -> `1C` slot `0` 跃升 20× 至 **`21987`** -> `4C` slots `0,1,8,9` 跃升 10× 至 **`[13022, 10657, 10683, 10350]`**（其余空闲核维持 `~1089`）。

### 3.3 CCD 数组（`12 × 2 @ 0x0934`）

- **Row 0**：`[3.05, 3.35] -> [3.10, 3.34] -> [3.04, 3.31] W`（**CCD Logic/L3 Power**）。
- **Row 1**：`[0.265, 0.288] -> [0.276, 0.291] -> [0.274, 0.298] W`（**CCD VDDM Power**）。
- **Row 2**：`[0.945, 0.945] -> [0.950, 0.950] V`（**CCD VDDM Voltage**）。
- **Rows 3 & 4**（CCD Sensor Max °C）：`1C`（CCD0）仅使 CCD0 升温（`24.87 -> 26.93 °C`，`+2.06 °C`；CCD1 仅 `+0.25 °C`）；`4C` 双 CCD 同升（`CCD0 26.52 °C`、`CCD1 29.45 °C`）。
- **Row 6（`0x0964`）**：`[5.5004, 5.5004] -> [5.5075, 5.5073] -> [5.5075, 5.5075] GHz`（**CCD Effective Freq**，与 Core Row 4 吻合至 4 位小数）。
- **Row 8（`0x0974`，CCD Scaled Counter Rate B）**：清晰隔离单/双 CCD 计算负载——空闲 `[2654.5, 2799.6]` -> `1C`（仅 CCD0）`[4044.1 (+52.3%), 2718.9 (-2.9%)]` -> `4C`（双 CCD）`[4098.5 (+54.4%), 3917.7 (+39.9%)]`。

---

## 4. Part 3 — 严格安全可逆实机写-回读-恢复验证（`W1–W5` 全通，`dmesg` Δ = `0`）

每项写测试均先核验省略 `--apply` 时的安全拒绝（`rc=2, error=-22`），并在 `try/finally` 保护下完成精确回读与 100% 原始值恢复；不触碰任何运行中散热/水泵通道、供电电压/倍频写入、SPD/EC 刷写或 `0xCF9`。

| 编号 | 测试对象 | BEFORE（写前基线） | APPLY -> READBACK_CHANGED | RESTORE -> READBACK_RESTORED | `dmesg` Δ | 状态 |
| --- | --- | --- | --- | --- | ---: | --- |
| **W1 Fan Control** | `ch0 CHA_FAN1P`（无负载 `0 RPM`；运行中 `ch6 W_PUMP+2` 全程零触碰，维持 `3229->3253 RPM`） | `mode=4, manual_duty=156 (61%), sf4=true, pwm=[153,160,170,186]` | `fan-apply --channel 0 --mode 0 --duty 161 --apply` -> 回读 `mode=0, manual_duty=161 (63.14%), sf4=false` | 两步恢复（`mode=0 duty=156` 后 `mode=4 sf4=true`）-> 与 `BEFORE` 100% 一致；`ch6` 配置字节全同 | `0` | **PASS** |
| **W2 DRAM RGB** | ENE Aura `0xe2`/`0xe6`（`--bus auto` -> `amd-fch-smb`） | `probe`: `slot_count=2` | `apply --mode static --r 0 --g 32 --b 64 --apply` -> `ok:true`（`rbg_wire_led0: "004020"`） | `dark --apply` -> `ok:true`（`rbg_wire_led0: "000000"`）；后检 `slot_count=2` | `0` | **PASS** |
| **W3 Per-Core CPPC** | CPU 15（`MSR 0xC00102B3`） | `max_perf=171, nom_perf=171, des_perf=0, epp=0, freq=5475 MHz` | 保守下调 `--max-perf 170 --apply` -> 回读 `max_perf=170, freq=5425 MHz`（`nom/des/epp` 未变） | `--max-perf 171 --apply` -> 回读 `max_perf=171, freq=5475 MHz`（与 `BEFORE` 100% 一致） | `0` | **PASS** |
| **W4 Process Affinity** | 无害子进程 `sleep 15` | `taskset -pc`: `0-15` | `affinity-apply --apply --pid $PID --threads 0,8` -> `taskset -pc`: `0,8`（`mask 0x101`） | `affinity-apply --apply --pid $PID --threads 0..15` -> `taskset -pc`: `0-15`（`mask 0xffff`），终止子进程 | `0` | **PASS** |
| **W5 SMU `0x00625700` 双层写门禁与健康复查** | SMU `0x00625700` + 全机健康 | `bclk-read=100 MHz`, `amd-pstates ok:true`, `fmax=5650 MHz` | `amd-pbo-fmax-set --mhz 5650 --apply`：**Layer 1**（`--expect-caps 0x000101e7` 手动超频位 -> `rc=2, error=-22`）与 **Layer 2**（`--expect-caps 0x000001e7` -> **`rc=3, error=-95 -ENOTSUP`, `write_attempted: false`**，拦截 `0x00625700 != 0x00625400`）双层命中 | `fmax-read=5650 MHz` 未变；`detect`（`is_dual_x3d: true, 192 MiB L3`）与 `vrmread-am5`（`VCore 52 W, VSOC 16.5 W`）健康 | `0` | **PASS** |

---

## 5. Part 4 — R14 落地的代码修复与 CI 同步（4 条主线）

### 5.1 解锁 AMD EXPO 1.1（`revision == 0x11`）解码

- **背景与 ELF 依据**：市售 AM5 DDR5 EXPO 模组广泛采用 `0x11`（EXPO 1.1），其 128 字节块布局（`832..959`、档案 1/2 @ `842`/`882`、共享 CRC-16 @ `958..959`）与 EXPO 1.0（`0x10`）完全一致；原版 ELF `ddr5_spd::refresh`（`0x7dced0..0x7dd0a7`）读取字节 `0x344` 仅用于显示并不拒绝 `0x11`。详见 [DDR5 EXPO 恢复文档](ddr5-expo-recovery.md) 与 [DDR5 EXPO 验证记录](ddr5-expo-validation.md)。
- **核心改动（10 文件）**：
  - [gui/core/spd.cpp](../gui/core/spd.cpp) & [gui/core/spd.h](../gui/core/spd.h)：`decodeExpo()` 放行 `out.revision == 0x10 || out.revision == 0x11`，其余全部版本号（`0x00`/`0x12`/`0x20`/`0xff` 等）仍以 `-ENOTSUP` 严格拒绝。
  - [gui/platformpanels.cpp](../gui/platformpanels.cpp)：面板描述更新为 `EXPO 1.0 / 1.1`，`showSpd()` 接受 `0x10 || 0x11` 并显示 `"Revision 0x10 (1.0)"` / `"Revision 0x11 (1.1)"`。
  - [gui/tests/spd_core_test.cpp](../gui/tests/spd_core_test.cpp)（62 组）、[gui/tests/r84_s06_core_test.cpp](../gui/tests/r84_s06_core_test.cpp)（752 断言）、[gui/tests/regression.cpp](../gui/tests/regression.cpp)、[cli/tests.cpp](../cli/tests.cpp)（保持 `--emit` 计数不变）与 [cli/test_process.py](../cli/test_process.py)：将负向 `-ENOTSUP` 版本门控从 `0x11` 迁移至 `0x12`，新增全 `0..255` 穷举版本门控、`0x11` 正向基础 + 增强时序解码及 `0x12` 拒绝回归。

### 5.2 Zen 5 Granite Ridge（`1Ah/44h`）P-state SVI3 9-bit 电压解码 + 只读 `amd-smu-read --profile granite-ridge` 与 `--help` 收口

- **Zen 5 `1Ah/44h` SVI3 9-bit 电气解码**：
  - [gui/core/amd_pstates.cpp](../gui/core/amd_pstates.cpp)：在 `amdPstateElectricalEncoding()` 中启用 `(family == 0x1a && model == 0x44) -> PstateElectricalEncoding::Svi3`，复用精确 9-bit SVI3 解码器（`vid = bit32 | bits[21:14]`，`vid == 0 -> VoltageOff / 0 mV`，`vid 1..511 -> 245 + 5*vid mV`，保留位 `62:33` 与 `IddValue`/`IddDiv` 守卫）；其余 `1Ah` 型号继续保持 `Unavailable`/`UnsupportedModel`。
  - [gui/tests/pstates_core_test.cpp](../gui/tests/pstates_core_test.cpp)（19 组）：覆盖 9950X3D2 实机 `P0 0x800000004ab3444c -> 5500 MHz / VID 205 / 1270 mV / 4.2 A`、9950X 实机 `P0 0x800000004ab44438 -> 5400 MHz / VID 209 / 1290 mV / 4.2 A` 与 `P1 0x80000000479e4258 -> 3000 MHz / VID 121 / 850 mV / 3.0 A`、全 `0..511` VID 与 16 个步进（`0x00b40f4x`）门控。
- **只读 `amd-smu-read --profile granite-ridge` 与 `--help` 对齐**：
  - [gui/core/amd_smu.h](../gui/core/amd_smu.h) & [gui/core/amd_smu.cpp](../gui/core/amd_smu.cpp)：拆分独立只读接口 `allowedSmuReadMessage()` 与 `readSmu()`（恒发全零参数 `{0..0}`），在 `Mailbox` 显式区分 BIOS SMU（PCI `0xf8`/`0xfc`）与 Granite Ridge RSMU（PCI `0xb8`/`0xbc` -> `0x3b10524`/`0x3b10570`/`0x3b10a40..0x3b10a54`），严格仅放行只读状态/元数据操作码 **`1`（TestMessage）、`2`（GetSmuVersion）、`5`（GetTableVersion）**；`allowedSmuMessage(SmuProfile::GraniteRidge, *)` 与 `sendSmu()` 对全部操作码保持 100% 关闭（`-EINVAL`、零硬件访问）。
  - [cli/commands.cpp](../cli/commands.cpp) & [gui/tests/amd_granite_controls_core_test.cpp](../gui/tests/amd_granite_controls_core_test.cpp)（14 组）& [cli/tests.cpp](../cli/tests.cpp)：`amd-smu-read` 开放 `--profile granite-ridge --message 1|2|5`，`amd-smu-send --profile granite-ridge` 继续在 `parse()` 以退出码 `2` 拒绝（顶层命令表与 `--emit` 计数不动）；同步更新 `amd-smu-probe`/`amd-smu-read`/`amd-smu-send` 的 `--help` 说明。

### 5.3 实机 W3 预检缺陷闭环：`writePercoreCppc` 显式 `has*` 字段掩码修复、`applyFanChannel` 审计与 `port/tests/test_*.py` 场景数同步

- **根因（W3 预检发现）**：此前 [gui/core/r84_s03_amd_oc.cpp](../gui/core/r84_s03_amd_oc.cpp) 的 `writePercoreCppc()` 以 `!= 0u` 作为字段存在哨兵（`in.epp != 0u`、`nomPerf != 0u`、`desPerf != 0u`），导致无法将 `epp`/`nomPerf`/`desPerf` 写回 `0`；同时无条件覆盖低 8 位 `maxPerf`（`lo = (lo & 0xffffff00u) | newMaxPerf`），若仅传入 `--epp` 会将原 `maxPerf` 清零。
- **修复方案**：
  - [gui/core/r84_s03_amd_oc.h](../gui/core/r84_s03_amd_oc.h) & [gui/core/r84_s03_amd_oc.cpp](../gui/core/r84_s03_amd_oc.cpp)：为 `PercoreCppcState` 新增四个默认 `false` 的显式掩码位 `hasMaxPerf`、`hasNomPerf`、`hasDesPerf`、`hasEpp`。当任意 `has*` 置位（`explicitMask == true`）时，逐字段按掩码精确更新 `MSR 0xC00102B3` 对应字节（允许写回 `0`，未选字段完整保留原值）；未设置掩码的旧式调用方保持向后兼容。
  - [cli/r9_d06_cmd.cpp](../cli/r9_d06_cmd.cpp) & [gui/r9_d06_amd_oc_widget.cpp](../gui/r9_d06_amd_oc_widget.cpp)：CLI `percore-cppc --op write` 绑定 `--max-perf`/`--freq-mhz`/`--nom-perf`/`--des-perf`/`--epp` 至对应 `has*`，零字段标志时以 `-EINVAL`（`rc=2`、零硬件访问）拒绝；GUI 表单提交时置位全部 4 个 `has* = true` 以支持将 `epp`/`desPerf`/`nomPerf` 清回 `0`。
  - 回归与变异测试：[gui/tests/r84_s03_core_test.cpp](../gui/tests/r84_s03_core_test.cpp)、[cli/tests/r9_d06_cli_test.cpp](../cli/tests/r9_d06_cli_test.cpp) 与 [gui/tests/r9_d06_gui_test.cpp](../gui/tests/r9_d06_gui_test.cpp) 覆盖仅改 `--epp 1` 保留 `max_perf=171`、`--epp 0` 真实清零恢复、`--des-perf 0 --nom-perf 0` 清零及零字段 `-EINVAL` 拒绝。
- **`applyFanChannel`（[gui/core/r84_s02a_board_vrm.cpp](../gui/core/r84_s02a_board_vrm.cpp)）审计**：W1 实测注意到寄存器 `0x09`（`manualDuty`）仅在 `mode == 0` 时写入；复核确认该顺序与原版 ELF `ASUS_FAN_CTL::apply_values_current_fan` 完全一致（并由 `gui/tests/r84_s02a_core_test.cpp` 锁定），恢复 `mode=4` + `manual_duty` 快照时需两步提交（`mode=0 + duty` 后 `mode=4`），保持 ELF 锁步且零改动。
- **CI 门禁同步（[port/tests/test_pstate_core.py](../port/tests/test_pstate_core.py)）**：全量核查全部 12 份 `port/tests/test_*.py` 场景组计数断言，已将 `port/tests/test_pstate_core.py` 断言从 `18` 同步为 `19`（其余 11 份已与实测完全一致；`spd_core_test` 与 `amd_granite_controls_core_test` 为 CTest 套件，`port/tests/` 无硬编码计数），确保云端 `portability / matrix` 一次通过。

---

## 6. 安全红线与验证状态

- **未触碰红线**：[port/abi/octool_hwio_abi.h](../port/abi/octool_hwio_abi.h)、[port/hal/octool_hwio.c](../port/hal/octool_hwio.c)、[port/hal/octool_hwio.h](../port/hal/octool_hwio.h) 及内核模块 `port/kmod/octool_hwio.c` 零改动（SHA-256 锁定未变）；Granite Ridge SMU `0x00625700`（`98.87.0`）全部 6 条写路径及 `amd-smu-send --profile granite-ridge` 保持硬拦截；`same_boot_verified=false` / `mp5_commit_verified=false` / `runtime_write_enabled=false` 及 `FlashEC` / `SlipstreamEC --live` `-EPERM` 保持不变。
- **本地已验证**：
  - EXPO 1.1：静态 Clang `spd_core_test`（62 组）与 `r84_s06_core_test`（752 断言）PASS，变异验证击杀恢复 PASS；Zig Linux x86_64 交叉编译通过；`cli/test_process.py` AST 通过。
  - Zen 5 SVI3 & Granite 只读 `amd-smu-read`：静态 Clang **7/7** 套件 PASS（`pstates_core_test` 19 组、`amd_granite_controls_core_test` 14 组、`fmax`/`scalar`/`curve` 各 9 组、`shaper` 25 组、`platform_core_test` 28 组），**3/3** 变异验证击杀恢复 PASS；Zig Linux x86_64 交叉编译 4/4 PASS。
  - `writePercoreCppc` `has*` 掩码、`applyFanChannel` 审计与 `port/tests/test_pstate_core.py`（`18 -> 19`）：R14 Wave 2 + 独立红队只读复审全部 **PASS**——静态 Clang **15/15** 套件 PASS（含 `r84_s03_core_test` 10 组、`r9_d06_cli_test`、`r84_s02a_core_test` 10 套件、3/3 变异验证双杀恢复）、Zig Linux `x86_64-linux-gnu.2.28` 交叉编译 **8/8** PASS、`port/tests/test_*.py` 全量 `unittest` **29 OK / 5 Linux-only skipped / 0 failed**。
  - 仓库合规门禁：`python port/ci/validate-local.py`（`abi_unchanged_hal_fix_pinned: true`、`docs_links: pass`、`source_archive: deterministic`）与 `python analysis/tools/check-r7-coverage.py --check` 均退出 `0`。
- **未运行，等 CI**：Linux 原生 `cli_test` / `cli/test_process.py`、Qt5 GUI（`gui/tests/regression.cpp` 与 `r9_d06_gui_test`）、11 发行版 RPM/DEB 打包与 Kbuild/QEMU 矩阵、以及 `v2.0.1-r14` 物理机复测均为**未运行，等 CI**。

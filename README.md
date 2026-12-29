# Instrumentum Superfrequentationis (OCTool for Linux)

**OCTool for Linux** 的跨发行版现代重构与深度逆向还原工程——覆盖 **Qt5 桌面 GUI**、**1:1 功能对齐的 Headless CLI (`octool-cli`)**、**安全加固的 `octool_hwio.ko` 内核硬件访问驱动**，以及 **Unicorn / Capstone / Ghidra 12.1.4 静态与固件逆向验证套件**。

> 当前版本：**`2.0.1`**（预发布 `v2.0.1-r9`，已合入 `main`）  
> 完整演进与逐阶段日志请查阅 [CHANGELOG.md](CHANGELOG.md) 与 [docs/recovery-status.md](docs/recovery-status.md)。

---

## 核心特性

### 1. 跨平台硬件监控与调参能力（Intel / AMD / 主板总线）
- **Intel 平台**：支持 W790 / W890 / Z790 / Alder Lake / Raptor Lake / Arrow Lake / Granite Rapids-SP / Nova Lake 的 MSR / OCMB / PCode / RAPL / HWP / TVB / OCTVB / VF 曲线、BCLK/时钟、内存时序与 XOC/PM 工具。
- **AMD 平台**：支持 TRX50 / WRX90 / X870E / Shimada Peak / Granite Ridge / Strix Halo 的 SMU / MP1 / RSMU / PBO / Curve Optimizer / Curve Shaper / Per-CCX OC / PStates / UMC 212 字段与 PM 遥测（保留离线固件与 HOB 审计支持）。
- **主板与外设总线**：支持 ASUS VRM（`vrm3701` / `vrm2825` / `vrm2901` / `vrm2940` / `vrm1356` / `vrm2308` / `vrm192c` / `vrm132` 等）、Nuvoton SuperIO 风扇 / HWM / SMBus / PECI / SB-RMI、动态 VClamp、时钟发生器（`clkgen` / `9595`）、DDR4/DDR5 SPD / XMP / EXPO / PMIC / RCD / CKD、DRAM RGB、I3C Master/Slave（38 类）及 Linux 原生 `termios` 串口 / `i2c-dev` / sysfs WHEA / `dlopen` IGCL / CPU 亲和性调度。

### 2. GUI 与 Headless CLI 100% 1:1 功能对齐
- **Qt5 桌面端 (`octool`)**：
  - 完整保留原有 **Tab 0–8** 核心平台面板索引与行为；
  - 新增 **Tab 9（`R8 Live Panels`）**（13 个实机总线面板：D01–D02）与 **Tab 10（`R9 Full Suite`）**（14 个全量交互面板：D03–D13）；
  - 提供顶部原版风格 5 组 **`QMenuBar`**（`Board Functions` / `CPU` / `Intel` / `DB Query` / `Others`，共 36 项快捷路由）；
  - 严格遵守**零启动硬件 I/O** 与**写前确认**机制，打开程序不会自动向主板或 CPU 发送任何写操作。
- **命令行端 (`octool-cli`)**：
  - 保留原有 71 条 R7 平台命令路由不变，并完整接入 **13 个领域 / 27 条 R9 命令**（支持 JSON 输出、离线快照导入/回放与显式 `--apply` 写门禁）；
  - 通过共享目录 `gui/core/r9_parity_catalog.{h,cpp}` 与自动化门禁测试 `r9_parity_gate_test` / `gui-regression` 保证 GUI 与 CLI 一一对应。

### 3. 安全加固与设计红线
- **受控内核驱动 (`octool_hwio.ko`)**：采用权限隔离（Polkit + 独立硬件访问协议）与安全加固策略，拒绝高危未受控 ioctl `0x19`（返回 `-EOPNOTSUPP`），EC 访问经由内核 ACPI 协调接口执行，避免与操作系统 ACPI 竞争。
- **`FlashEC` 实时刷写硬拦截**：严禁向物理主板 SPI EC 执行在线刷写（CLI 与 GUI 均强制返回 `-EPERM`），仅保留离线 ROM 校验与补丁功能。
- **X870E Granite Ridge 写路径保守边界**：在未经物理实机同启与 MP5 提交验证前，始终强制保持 `same_boot_verified=false`、`mp5_commit_verified=false`、`runtime_write_enabled=false`。
- **高危复位双门禁**：`outb(0xCF9, 0x0E)` 等强制复位动作保留显式双重确认，禁止静默触发。

---

## 支持矩阵（11 个 Linux 发行版 × 内核 / 桌面 / CLI）

每次合并与发布均通过 GitHub Actions 全量跨平台矩阵验证（核心库、11 发行版 CLI、11 发行版桌面/Polkit/Qt5 与 11 发行版真实内核 VM）：

| 发行版系列 | 已验证目标 | 软件包格式 | GUI / CLI / DKMS |
| :--- | :--- | :---: | :---: |
| **Enterprise Linux** | EL7 (OL 7.9)、EL8、EL9、EL10 | `.rpm` | 完整支持（EL7/EL8 附静态 Qt5 兼容基线） |
| **Debian** | Debian 11、Debian 12、Debian 13 | `.deb` | 完整支持 |
| **Ubuntu** | Ubuntu 20.04、22.04、24.04、26.04 | `.deb` | 完整支持（含 X11 / Mutter Xwayland） |
| **便携核心库 (`octool_core`)** | Linux GCC 7–15 / Clang / ASan+UBSan、Windows MSVC | 静态库 + CTest | 离线解码、协议编解码与单测 |

---

## 快速安装与使用

### 从 GitHub Releases 安装（推荐）
从 [Releases](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/releases) 下载对应发行版的 3 个安装包（`octool-hwio-dkms`、`octool`、`octool-cli`）与 `SHA256SUMS.txt`：

```bash
# 1. 校验完整性
sha256sum -c SHA256SUMS.txt --ignore-missing

# 2. 安装（Rocky / RHEL / Alma / CentOS 8/9/10）
sudo dnf install -y ./octool-hwio-dkms-2.0.1-1.el9.noarch.rpm \
                    ./octool-2.0.1-1.el9.x86_64.rpm \
                    ./octool-cli-2.0.1-1.el9.x86_64.rpm

# 2. 安装（Ubuntu 24.04；其余 Ubuntu / Debian 请替换为对应发行版文件名）
sudo apt-get update
sudo apt-get install -y ./octool-hwio-dkms-2.0.1-1.ubuntu24.04.amd64.deb \
                        ./octool-2.0.1-1.ubuntu24.04.amd64.deb \
                        ./octool-cli-2.0.1-1.ubuntu24.04.amd64.deb
```

> **Debian / Ubuntu 安装提示**：
> - 请始终直接通过 `sudo apt-get install -y ./...deb` 安装，以便自动解析并拉取所需依赖；**切勿**先单独执行 `dpkg -i` 而不运行 `sudo apt-get --fix-broken install -y`。
> - 无桌面环境的 Headless 服务器可仅安装 `octool-hwio-dkms` 与 `octool-cli`（**零 Qt / X11 / Wayland 依赖**）。

### 基本只读验证与启动
```bash
# 检查内核模块与设备节点（内核模块名为 octool_hwio；字符设备节点沿用原版 ABI /dev/mydev，权限 0600 仅 root 可访问）
lsmod | grep octool_hwio
ls -l /dev/mydev

# 查看全部 13 域 / 27 条 CLI <-> GUI 对齐目录
octool-cli r9-parity --json
octool-cli --help

# 只读系统诊断、硬件清单与 VRM 遥测（无写操作）
sudo octool-cli diagnose
sudo octool-cli inventory
sudo octool-cli r9-vrm-monitor vrmread-am5 --json
sudo octool-cli r9-vrm-monitor vrmread-ecram --json

# 启动 Qt5 桌面 GUI（无显示环境可用 --diagnose）
octool
octool --diagnose
```

---

## 从源码构建与本地测试

### 构建核心库与 Headless CLI（Linux）
```bash
cmake -S cli -B build/cli -DCMAKE_BUILD_TYPE=Release
cmake --build build/cli --parallel
ctest --test-dir build/cli --output-on-failure
```

### 构建 Qt5 GUI 与回归测试（Linux）
```bash
mkdir -p build/gui && cd build/gui
qmake ../../gui/octool.pro
make -j"$(nproc)"
```

### 运行跨平台离线门禁与静态检查
```bash
python3 port/ci/validate-local.py
make -C port/tests check
python3 -m unittest discover -s port/tests -p 'test_*.py' -v
```

---

## 仓库目录结构

```text
.
├── gui/                  # Qt5 GUI 主程序、Tab 0-10 面板、顶部 QMenuBar 及 gui/core 跨平台核心库
├── cli/                  # Headless CLI (octool-cli)、13 域命令实现及 CTest 套件
├── port/                 # octool_hwio.ko 内核驱动、ABI/HAL 封装、Polkit 策略、RPM/DEB 打包与 CI 脚本
├── analysis/             # Unicorn / Capstone / Ghidra 12.1.4 (REA) 逆向回放、固件分析与覆盖率门禁工具
├── docs/                 # 架构文档、13 域对齐矩阵、平台恢复记录、验证报告与实机验收指南
├── CHANGELOG.md          # 完整开发与发版日志
└── VERSION               # 当前版本号 (2.0.1)
```

---

## 重要文档索引

- **总文档导航**：[docs/README.md](docs/README.md)
- **整体还原进度与边界**：[docs/recovery-status.md](docs/recovery-status.md)
- **R9 13 域 CLI ↔ GUI 1:1 对齐说明**：[docs/r9-gui-cli-parity.md](docs/r9-gui-cli-parity.md)
- **Headless CLI 使用手册**：[docs/headless-cli.md](docs/headless-cli.md)
- **多发行版构建、运行与打包指南**：[docs/multi-distro.md](docs/multi-distro.md)（含 [EL7 专项说明](docs/el7-port.md)）
- **内核驱动能力与 45 函数矩阵**：[docs/r8-kmod-45func-matrix.md](docs/r8-kmod-45func-matrix.md)
- **物理真机验收与安全操作清单**：[docs/hardware-acceptance.md](docs/hardware-acceptance.md)
- **验证状态总览**：[docs/verification-status.md](docs/verification-status.md)
- **初始重构架构指南**：[port/docs/refactor-guide.md](port/docs/refactor-guide.md)

---

## 当前验证边界声明

- 本仓库所有核心逻辑、302 项 Qt5 回归测试、11 个 Linux 发行版打包/安装/Polkit/内核 VM、Unicorn x86_64 指令级回放及 18 组云端 Ghidra 12.1.4 反编译校验均已自动化通过。
- **物理主板与 CPU 真机总线调参**仍需结合具体硬件平台逐项实测（参见 [docs/hardware-acceptance.md](docs/hardware-acceptance.md)）；在执行任何电压、频率、VRM 或内存写操作前，请先以只读模式确认传感器与总线探测正常。

# R8.5 Offline Packaging, `mylib` Staging & PolicyKit Verification

本文档记录 Route B 路线下对新版 Linux 原包（`octool-linux/`，59 个文件）与仓库多发行版打包/授权体系的离线核验结论、私有部署暂存（staging）规范、`PK-01..PK-08` 策略测试口径，以及离线验证与物理真机验收的严格分离矩阵。

对应自动化校验与离线模拟工具见 [verify_r85_packaging.py](../analysis/tools/verify_r85_packaging.py)；原件静态盘点基线见 [r8-linux-inventory.json](validation/r8-linux-inventory.json) 与 [r8-recovery-plan.md](r8-recovery-plan.md)；物理真机验收边界以 [hardware-acceptance.md](hardware-acceptance.md) 为准。

---

## 1. 原件只读边界与禁用脚本

`octool-linux/` 与 `dist/octool-linux.zip` 全程保持**严格只读**，不修改原文件、不纳入源码提交或源码归档（`octool-*-src.tar.gz`），且**严禁执行**原包内任何安装脚本或加载原版 `.ko` 模块：

| 原件脚本 | 存在范围 | 禁用原因（静态审计结论） |
|---|---|---|
| `octool-linux/install_libs.sh` | 新版独有（10,617 B） | 向宿主机 `/lib/` 与 `/lib/x86_64-linux-gnu/` 全局写符号链接；115 次 `link_if_missing` 中仅 9 次匹配 `mylib/` 内实际文件名，41 次指向无版本号 `.so`，65 次指向完全不存在的库；若在非 Ubuntu 22.04 宿主机覆盖系统 C/C++ 运行库将破坏系统二进制。 |
| `run_lib.sh` | 旧版 zip 独有（5,916 B） | 在建立链接前先执行 `sudo unlink /lib/x86_64-linux-gnu/libc.so.6`，直接导致后续 `sudo` 无法加载 `libc.so.6` 而破坏宿主机；同时将 44 字节 `IntxLNK` 文件软链至 `/usr/local/lib/libhwloc.so.15`。 |
| `aptinstalls.sh` | 旧版 zip 独有（1,755 B） | 含命令拼写粘连错误、混用 RPM 包名（`libxcb-devel`、`mesa-libGL-devel` 等），且缺少 `libbluetooth3` 与 `libhwloc15`。 |
| `peter_kernel{_old,,_new}.ko` | 新旧逐字节一致（6.2 / 6.8 / 6.17） | 仅作只读 SHA-256 与静态分析对照，不在离线/开发机加载。 |

全部 59 个 `octool-linux/` 文件经 [verify_r85_packaging.py](../analysis/tools/verify_r85_packaging.py) 逐字节校验，与 [r8-linux-inventory.json](validation/r8-linux-inventory.json) 中 `package.new_sha256` **59/59 完全一致（0 偏差）**。

---

## 2. `mylib/` 52 文件复用与 `libhwloc` `IntxLNK` 还原

`octool-linux/mylib/` 共 52 个文件（100,253,600 字节），与旧版 `dist/octool-linux.zip` 逐字节一致：

| 类别 | 数量 | 体积（字节） | 审计结论与复用策略 |
|---|---:|---:|---|
| 直接 `DT_NEEDED` ELF（含 `libhwloc.so.15.6.2`） | 35 | 14,929,240 | 均按原字节复制到私有暂存目录 `opt/octool/mylib/`，逐文件校验 SHA-256。 |
| 间接传递依赖 ELF | 12 | 33,874,024 | 从上述 35 个 ELF 出发经 `DT_NEEDED` 传递可达；除 `ld-linux-x86-64.so.2` 外，47 个可达 ELF 在目录内自闭合。 |
| 未引用 OpenCV 4.14 冗余 ELF | 3 | 51,450,248 | `libopencv_core.so.414`、`libopencv_imgcodecs.so.414`、`libopencv_imgproc.so.414`：在 `octool` 中为 0 引用、0 符号导入，且携带开发机硬编码 `RUNPATH: /home/peter/Transcend_P1/opencv2/lib`。原始 50-ELF 清单中按原字节保留，在非 glibc 兼容视图中排除。 |
| 44 字节 `IntxLNK\x01` 占位文件 | 2 | 88 | `libhwloc.so` 与 `libhwloc.so.15`（相同 SHA-256 `07f90a549bf5da3f428277363910b1cab7aadf533078ce5e47c45667aa4f5845`）。禁止直接复制到 Linux 私有目录，必须还原为真实 POSIX 相对符号链接。 |

### 2.1 `mylib/` 50 个 ELF 的关键安全与 ABI 属性

- **栈可执行标志（`PT_GNU_STACK`）**：全部 **50/50** 个 `mylib/` ELF 均为 `PT_GNU_STACK = 6 (RW)`（0 个 RWE）。对比之下，原版 `octool-linux/octool` 主程序为 `PT_GNU_STACK = 7 (RWE)`，而重构版 Route B 产物通过 [port/tools/check_elf.py](../port/tools/check_elf.py) 强制要求 `PT_GNU_STACK = RW`（禁用可执行栈）。
- **EL8 ABI 基线（`GLIBC_2.28` / `GLIBCXX_3.4.25` / `CXXABI_1.3.11`）**：`mylib/` 来自 Ubuntu 22.04（`GLIBC 2.35`），共 **20/50** 个 ELF 的 `SHT_GNU_verneed` 超出 EL8 下限（含 `libhwloc.so.15.6.2` 需 `GLIBC_2.34`、`libicuuc.so.70` 需 `GLIBC_2.34` 等）。
- **`GLIBC_PRIVATE` 加载器耦合红线**：`mylib/libc.so.6` 与 `mylib/libm.so.6` 均要求 `ld-linux-x86-64.so.2::GLIBC_PRIVATE`。在 EL8（glibc 2.28）、EL9（2.34）、Ubuntu 24.04（2.39）或 EL10（2.39）宿主机上，**绝不可将 `mylib/libc.so.6`、`libm.so.6`、`libgcc_s.so.1`、`libstdc++.so.6` 置于宿主机默认加载器的 `LD_LIBRARY_PATH` 中**，否则会因 `GLIBC_PRIVATE` ABI 不匹配立即崩溃。私有部署采用以下两种隔离模式之一：
  1. **非 glibc 兼容视图（`opt/octool/mylib-nonglibc/`）**：仅通过相对符号链接暴露 43 个非 C/C++ 核心运行库且非 OpenCV 冗余 ELF + 2 个 `libhwloc` 链接（共 45 项），由宿主机 glibc / `ld-linux-x86-64.so.2` 提供 `libc.so.6` / `libm.so.6` / `libstdc++.so.6` / `libgcc_s.so.1`；
  2. **完整匹配加载器隔离**：如需针对原版 Ubuntu 22.04 二进制运行诊断性闭包，须配套同版本 Ubuntu 22.04 `ld-linux-x86-64.so.2 --inhibit-cache --library-path`（见 `port/legacy/run.sh` 模式），严禁污染宿主机 `/lib`。

### 2.2 `libhwloc` `IntxLNK\x01` 格式与 Linux POSIX 符号链接还原

原包中 `octool-linux/mylib/libhwloc.so` 与 `octool-linux/mylib/libhwloc.so.15` 均为 **44 字节** WSL1/Windows Interix 符号链接记录：

- 偏移 `0..7`（8 字节魔数）：`49 6e 74 78 4c 4e 4b 01`（ASCII `IntxLNK\x01`）
- 偏移 `8..43`（36 字节 UTF-16LE，无结尾 NUL）：`libhwloc.so.15.6.2`
- Linux 原生 `ld.so` 与 `readelf` 均拒绝此类常规文件（`Not an ELF file` / `file too short`）。

私有暂存目录在 Linux 上将其还原为目录内相对 POSIX 符号链接，并校验无路径逃逸：

```text
<STAGE_ROOT>/opt/octool/mylib/libhwloc.so    -> libhwloc.so.15.6.2
<STAGE_ROOT>/opt/octool/mylib/libhwloc.so.15 -> libhwloc.so.15.6.2
```

在离线 Ubuntu 24.04.5 LTS VM 中实测对比：

- 原始 44 字节 `IntxLNK` 文件被 `readelf -d` 拒绝（非零退出）；
- 还原后的 POSIX 符号链接 `libhwloc.so.15` 通过 `readelf -d`（`SONAME: [libhwloc.so.15]`，`NEEDED: [libm.so.6], [libc.so.6]`）、`readelf -W -l`（`GNU_STACK ... RW`）与 `ldd`（0 `not found`）。

---

## 3. `libbluetooth.so.3` 与 11 个缺失直接依赖审计

新版 `octool-linux/octool` 共 46 个 `DT_NEEDED`（且启用 `DF_BIND_NOW | DF_1_NOW`，无 `RPATH`/`RUNPATH`），其中 35 个由 `mylib/` 提供（含还原后的 `libhwloc.so.15`），以下 **11 个直接依赖不在 `mylib/` 内**。由于 `DF_BIND_NOW` 要求在 `main()` 之前完成全部动态依赖解析，任意缺失均会导致加载器以退出码 `127` 中止启动：

| # | `DT_NEEDED` SONAME | 直接导入符号数 | 版本需求（`verneed`） | 关键 ABI / 启动风险 | Deb / RPM 运行时包 | Ubuntu 24.04.5 VM 实测（`ldconfig -p`） |
|---:|---|---:|---|---|---|---|
| 1 | `ld-linux-x86-64.so.2` | 1 | `GLIBC_2.3`（+ `mylib/libc.so.6` 需 `GLIBC_PRIVATE`） | 若加载 `mylib/libc.so.6` 必须严格匹配 Ubuntu 22.04 `2.35` 加载器 | `libc6` / `glibc` | 存在 (`/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2`) |
| 2 | **`libbluetooth.so.3`**（R8 新增） | **0** | *(无)* | 尽管符号导入为 0，在 `DF_BIND_NOW` 下缺失即于 `main()` 前以 `rc=127` 中止启动（Ubuntu 24.04 VM `ld-linux --list` 实测复现） | `libbluetooth3` / `bluez-libs` | **缺失** |
| 3 | `libdbus-1.so.3` | 85 | `LIBDBUS_1_3` | 依赖 `libsystemd.so.0`；`LIBDBUS_1_3` 跨发行版稳定 | `libdbus-1-3` / `dbus-libs` | 存在 (`/lib/x86_64-linux-gnu/libdbus-1.so.3`) |
| 4 | `libudev.so.1` | 8 | `LIBUDEV_183`, `LIBUDEV_196` | EL8–10 / Deb11–13 / U20–26 均满足 | `libudev1` / `systemd-libs` | 存在 (`/lib/x86_64-linux-gnu/libudev.so.1`) |
| 5 | `libglib-2.0.so.0` | 16 | *(无版本)* | 传递依赖在不同发行版间分为 `libpcre.so.3`（U20/22/Deb11）与 `libpcre2-8.so.0`（U24+/Deb12+/EL9+） | `libglib2.0-0t64` / `glib2` | 存在 (`/lib/x86_64-linux-gnu/libglib-2.0.so.0`) |
| 6 | `libpcre2-16.so.0` | 14 | *(无版本)* | 原版静态 Qt 使用系统 PCRE2；仓库 EL8 SDK 使用 `-qt-pcre` 避免外链 | `libpcre2-16-0` / `pcre2-utf16` | 存在 (`/lib/x86_64-linux-gnu/libpcre2-16.so.0`) |
| 7 | `libdrm.so.2` | 26 | *(无版本)* | 原版 EglFS/KMS 与 Wayland-DRM 插件引入 | `libdrm2` / `libdrm` | 存在 (`/lib/x86_64-linux-gnu/libdrm.so.2`) |
| 8 | `libXcomposite.so.1` | 1 | *(无版本)* | 原版 `QWaylandXCompositeGlxPlatformIntegrationPlugin` 引入 | `libxcomposite1` / `libXcomposite` | **缺失** |
| 9 | `libwayland-client.so.0` | 28 | *(无版本)* | **ABI 风险**：导入 `wl_proxy_marshal_flags`（Wayland >= 1.20），在 Ubuntu 20.04 / Debian 11 / 旧 EL8 不可用 | `libwayland-client0` / `libwayland-client` | 存在 (`/lib/x86_64-linux-gnu/libwayland-client.so.0`) |
| 10 | `libwayland-cursor.so.0` | 5 | *(无版本)* | 原版静态 `QWaylandIntegrationPlugin` 引入 | `libwayland-cursor0` / `libwayland-cursor` | **缺失** |
| 11 | `libwayland-egl.so.1` | 4 | *(无版本)* | 原版静态 `QWaylandEglPlatformIntegrationPlugin` 引入 | `libwayland-egl1` / `libwayland-egl` | **缺失** |

> **Route B 重构产物约束**：仓库静态 Qt 5.15.18 构建（`QTPLUGIN.platforms = qxcb qoffscreen`）主动排除 Wayland 插件与未使用的 `-lbluetooth` 直链，从而避免 `wl_proxy_marshal_flags` 跨发行版失效与 `libbluetooth.so.3` 强制启动中止。

---

## 4. PolicyKit 策略契约、普通用户启动与拒绝零设备操作保证

### 4.1 原版 `com.octool.qt.policy` 与仓库最小权限 `com.octool.hwio.policy` 对照

| 属性 | 原版 `octool-linux/com.octool.qt.policy` | 仓库 [com.octool.hwio.policy](../port/packaging/com.octool.hwio.policy) |
|---|---|---|
| 完整性校验 | 936 字节，SHA-256 `f810f20346a9746a8eebc3928d0c9066c70350d0a9fdf041bd6565733164f1c1`（严禁篡改） | 随源码仓版本化管理 |
| Action ID | `com.tesbuild9.qt.myaction-name` | `com.octool.hwio` |
| `defaults` (`any`/`inactive`/`active`) | `auth_admin_keep`（缓存管理员凭据） | `auth_admin`（不缓存凭据，显式逐次认证） |
| `org.freedesktop.policykit.exec.path` | `/usr/bin/octool` | `/opt/octool/bin/octool-hwio-helper` |
| `org.freedesktop.policykit.exec.allow_gui` | `true`（向提权进程传递 `DISPLAY` 与 `XAUTHORITY`） | **缺省 / 禁止**（helper 无任何 Qt/X11 代码） |
| GUI 进程权限模型 | 经 `pkexec /usr/bin/octool` 时整个 GUI 以 UID 0 运行 | GUI 始终以普通用户运行；仅隔离的 helper 进程经 `AF_UNIX` `SOCK_STREAM` 接收请求 |

### 4.2 `/usr/bin/octool` 规范路径绑定规则

`pkexec` 对 `org.freedesktop.policykit.exec.path` 执行严格的**规范绝对路径**精确匹配：

- 仅当目标可执行文件解析后的规范路径严格等于 `/usr/bin/octool` 时，才匹配 `com.tesbuild9.qt.myaction-name` 并授予 `allow_gui=true`（保留 `DISPLAY` / `XAUTHORITY`）。
- 任何开发目录或非规范路径（如 `./octool`、`/tmp/dev/octool`、`/opt/octool/bin/octool-real`、`/usr/bin/../tmp/octool`、`/usr/bin/octool-cli` 或指向开发目录的符号链接）均**不得匹配该策略**，亦不得获得 `allow_gui` 或宣称已获授权。
- 安装目标文件权限须为 `root:root 0644`（`/usr/share/polkit-1/actions/com.octool.qt.policy`）与 `root:root 0755`（`/usr/bin/octool`）；严禁按旧版 `readme.txt` 修改 `/usr/share/polkit-1/actions` 或 `/usr/bin` 属主。

### 4.3 普通用户离线启动与拒绝授权零设备操作保证

依据 [port/runtime/octool](../port/runtime/octool)、[gui/access.cpp](../gui/access.cpp)、[gui/platform/linux_helper.cpp](../gui/platform/linux_helper.cpp) 与 [gui/platform/helper_main.cpp](../gui/platform/helper_main.cpp)：

1. **普通用户离线启动**：不要求 root 权限、不要求 `/dev/mydev`、`/dev/mem` 或 `/dev/cpu/*/msr`，亦不隐式触发 `pkexec`；`--diagnose` 无需 `DISPLAY` 即可返回 `register_access_tested = false`；缺少 `DISPLAY` 且未显式指定 `QT_QPA_PLATFORM` 时以退出码 `2` 明确失败（绝不静默退回 `offscreen`）。
2. **拒绝 / 取消 / 超时零设备操作保证**：
   - PolicyKit 拒绝或无认证代理（`pkexec` 退出码 `127`）→ 映射为 **`-EACCES`**；
   - 用户取消认证对话框（`pkexec` 退出码 `126`）→ 映射为 **`-ECANCELED`**；
   - 认证超时 → 映射为 **`-ETIMEDOUT`**，并主动终止与回收子进程（无孤儿进程残留）；
   - 未提权直接执行 helper → 退出码 `77`；未通过配对套接字调用 helper → 退出码 `64`；
   - 上述所有拒绝/异常路径均满足：**0 次 MSR/MMIO/PCI/EC/I2C/CPUID/ioctl/open/mmap 设备操作**、**0 次自动重试**、原有离线界面状态保持完整可用。
3. **授权后退出回收**：授权后若 GUI 断开 IPC 连接（socket/stdin EOF），helper 立即退出（退出码 `0`）且不残留后台特权进程。

---

## 5. 私有暂存布局、源码归档卫生与 `PK-01..PK-08` 自动化验证

### 5.1 私有 Linux 暂存目录结构（零宿主机污染）

[verify_r85_packaging.py](../analysis/tools/verify_r85_packaging.py) 的 `--stage-linux-dir <DIR>` 模式在调用方指定隔离目录内构建如下结构（并前后快照 Linux 宿主机 `/lib` 与 `/lib/x86_64-linux-gnu` 断言零改动）：

```text
<STAGE_ROOT>/
├── usr/
│   ├── bin/
│   │   └── octool                          # 0755 — 复制自 port/runtime/octool（纯 LF）
│   └── share/polkit-1/actions/
│       ├── com.octool.qt.policy            # 0644 — 原件逐字节复本（SHA f810f203...64f1c1）
│       └── com.octool.hwio.policy          # 0644 — 仓库最小权限策略
└── opt/octool/
    ├── mylib/                              # 50 个未修改原件 ELF + 2 个还原的 libhwloc POSIX 符号链接
    ├── mylib-nonglibc/                     # 43 个非 glibc/非 OpenCV ELF + 2 个 libhwloc 链接（45 项）
    └── manifest-r85.json                   # 全量 SHA-256 与符号链接清单
```

### 5.2 源码归档卫生门禁（[port/tools/make_source.py](../port/tools/make_source.py)）

`make_source.py` 已在 `SKIP_DIRS` 中排除 `octool-linux`、`.tmp-codex`、`build`、`dist`、`.git`、`__pycache__`，并在 `SKIP_SUFFIXES` 中排除 `.ko`、`.so`、`.zip`、`.key`、`.der`、`.pem`、`.qcow2`、`.img`。`verify_r85_packaging.py` 同时支持零写入内存预演（`--check`）与实际调用 `make_source.py` 产物 tarball 逐项扫描（`--stage-linux-dir` / `--work-dir`），强制断言：

- `0` 条 `octool-linux/` 条目；
- `0` 条 `.tmp-codex/` 条目；
- `0` 条 `*.ko` 与 `*.so` / `*.so.*` 条目；
- `0` 条原版二进制包 `com.octool.qt.policy` 条目（仅保留仓库源码内 `port/packaging/com.octool.hwio.policy`）。

### 5.3 `PK-01..PK-08` 离线测试项与实跑验证记录

| 用例编号 | 验证内容 | Windows 主机实测（Python 3.14.8） | 离线 Ubuntu 24.04.5 LTS VM 实测（Linux 6.8.0-151-generic，Python 3.12.3，`uid=1000`） |
|---|---|---|---|
| **Original-59** | `octool-linux/` 59 文件只读 SHA-256 校验 | PASS（59/59，0 偏差） | PASS（59/59，`chmod -R a-w`，0 偏差） |
| **mylib-52** | 50 ELF（`PT_GNU_STACK=RW`、SONAME、DT_NEEDED、3 OpenCV 4.14 冗余标注）+ 2 `IntxLNK\x01` 解析 | PASS（50 ELF / 0 RWE / 2 IntxLNK / 35 直链 / 12 传递 / 3 OpenCV / 11 缺失 / 20 超 EL8） | PASS（完全一致） |
| **Policies** | `com.octool.qt.policy` SHA-256 与 XML 严格校验 + `com.octool.hwio.policy` 对照 | PASS | PASS |
| **PK-01** | 普通用户离线启动（无 root、无硬件、0 `pkexec`、0 设备操作） | PASS（静态启动脚本契约） | PASS（`uid=1000`，实跑 `/bin/sh <stage>/usr/bin/octool` 缺 `DISPLAY` 退出码 `2`） |
| **PK-02** | PolicyKit XML 策略加载与动作/默认权限/注解核验 | PASS（离线 XML 校验） | PASS（离线 XML 校验；记录离线 VM 未安装 `polkitd`/`pkaction`，实机/CI 由 [helper-smoke.py](../port/ci/helper-smoke.py) 覆盖） |
| **PK-03** | `/usr/bin/octool` 规范路径正反例绑定（8 组路径含开发目录、`..` 穿越与符号链接 + `hwio` 对照） | PASS（8/8） | PASS（8/8） |
| **PK-04** | 模拟 PolicyKit **DENY**（子进程 `exit 127` → `-EACCES`，0 设备操作，0 自动重试） | PASS（`device_ops=0`） | PASS（`device_ops=0`） |
| **PK-05** | 模拟 PolicyKit **CANCEL**（`exit 126` → `-ECANCELED`）与 **TIMEOUT**（`-ETIMEDOUT` + 子进程回收） | PASS（`device_ops=0`，`child_reaped=true`） | PASS（`device_ops=0`，`child_reaped=true`） |
| **PK-06** | 模拟 PolicyKit **ALLOW**（规范路径校验、`allow_gui` 环境变量透传/剥离、`Hello` 握手、EOF 干净退出 `0`） | PASS（`dev-dir` 被拒且 `0` ops） | PASS（完全一致） |
| **PK-07** | 无代理拒绝（`127`）与未提权/未连接 helper 退出码契约（`77` / `64`，0 设备操作） | PASS | PASS（记录离线 VM `real_pkexec_in_env=false`） |
| **PK-08** | 私有暂存 `mylib` 符号链接还原、`readelf`/`ldd` 与 11 缺失依赖审计 | PASS（静态闭包；标注非 POSIX 宿主机） | PASS：**真实 POSIX 符号链接**；`readelf -d` 拒收原始 44B `IntxLNK` 并通过还原链接；`ldd` 验证 `mylib-nonglibc/` 全部 **45/45** 项（0 `not found`）；`LD_TRACE_LOADED_OBJECTS=1` 经私有目录解析 43 项、宿主机 19 项（0 `GLIBC_PRIVATE` / 0 `file too short`），精确报告 4 缺失库（含 `libbluetooth.so.3`）；`ld-linux --list` 实测因缺失 `libbluetooth.so.3` 返回 `rc=127`；宿主机 `/lib` 零变更 |
| **Source Hygiene** | `make_source.py` 输出 tarball 零泄漏校验 | PASS（实跑 `octool-2.0.1-src.tar.gz`，0 泄漏） | PASS（存在只读 `octool-linux/` 时实跑 `octool-2.0.1-src.tar.gz`，0 泄漏） |
| **Mutation Tests** | `--self-test-mutations` 15 项负向篡改验证（策略路径/`allow_gui`/XML 损坏、5 类 tarball 泄漏、3 类坏 `IntxLNK`、开发目录拒绝、拒绝零设备操作、清单 SHA 篡改、合成 RWE 栈 ELF） | PASS（15/15） | PASS（15/15） |

### 5.4 复现命令

Windows（PowerShell 5.1，临时目录严格隔离在 `.tmp-codex\dev-r85\`）：

```powershell
$root = (Get-Location).Path
$py   = Join-Path $root '.tmp-codex\venv-r8\Scripts\python.exe'
$dev  = Join-Path $root '.tmp-codex\dev-r85'
$env:TEMP = $env:TMP = $env:TMPDIR = Join-Path $dev 'tmp'
$env:PYTHONDONTWRITEBYTECODE = '1'
New-Item -ItemType Directory -Force -Path $env:TEMP | Out-Null

# 零磁盘写入只读检查
& $py -B "$root\analysis\tools\verify_r85_packaging.py" --check
if ($LASTEXITCODE -ne 0) { throw "R8.5 zero-write check failed" }

# 完整私有暂存 + 真实 make_source.py 卫生检查 + 15 项变异测试
& $py -B "$root\analysis\tools\verify_r85_packaging.py" --check `
    --stage-linux-dir "$dev\stage" --self-test-mutations `
    --json-out "$dev\win-report.json"
if ($LASTEXITCODE -ne 0) { throw "R8.5 full staging check failed" }
```

Linux（隔离环境或离线 Ubuntu 24.04 VM，普通用户执行）：

```sh
python3 -B analysis/tools/verify_r85_packaging.py --check \
  --stage-linux-dir /home/qa/work/stage-r85 \
  --self-test-mutations \
  --json-out /home/qa/work/linux-report.json
```

---

## 6. R8.5 离线验证 vs 物理真机验收分离矩阵

严格遵循 [hardware-acceptance.md](hardware-acceptance.md) 与 [recovery-status.md](recovery-status.md) 的非混淆红线：**任何离线、容器、QEMU VM 或模拟后端的通过，均不得替代物理真机签收**。

### 6.1 离线 / 一次性 VM / CI 可签收项（Offline Sign-Off）

| 序号 | 验证项 | 当前状态 | 证据 / 执行位置 |
|---:|---|---|---|
| O-1 | 59 个 `octool-linux/` 原件只读 SHA-256 完整一致 | **已通过** | Windows + Ubuntu 24.04 VM（`verify_r85_packaging.py`） |
| O-2 | 50 个 `mylib/` ELF（0 RWE、SONAME、35/12/3 分类、20 超 EL8、2 `GLIBC_PRIVATE`）与 2 个 44B `IntxLNK\x01` 审计 | **已通过** | Windows + Ubuntu 24.04 VM |
| O-3 | 私有暂存目录还原真实 POSIX `libhwloc.so` / `libhwloc.so.15` 符号链接、`readelf`/`ldd` 45/45 项解析、11 缺失依赖（含 `libbluetooth.so.3`）实测、宿主机 `/lib` 零改动 | **已通过** | Ubuntu 24.04.5 LTS 离线 QEMU VM（已干净关机，只读基底镜像 SHA-256 未变） |
| O-4 | `com.octool.qt.policy` 原件完整性与 XML 绑定 `/usr/bin/octool` + `com.octool.hwio.policy` 对照 + `PK-01..PK-08` 离线模拟（拒绝/取消/超时 0 设备操作） | **已通过** | Windows + Ubuntu 24.04 VM（含 15/15 变异验证） |
| O-5 | `make_source.py` 输出 tarball 零泄漏（0 `octool-linux/`、0 `.tmp-codex/`、0 `*.ko`、0 `*.so*`） | **已通过** | Windows + Ubuntu 24.04 VM（[validate-local.py](../port/ci/validate-local.py) 同步门禁） |
| O-6 | 真实 `dbus-daemon` + `polkitd` + `pkaction` + 无代理 `pkexec` 拒绝、11 发行版 DEB/RPM/DKMS 生命周期与 3 套内核构建/QEMU 启动探针 | **未运行，等 CI** | GitHub Actions `portability.yml`（[helper-smoke.py](../port/ci/helper-smoke.py) 等） |

### 6.2 物理真机验收项（Hardware Sign-Off — 本轮严格保持“未验收”）

以下项目**严禁**以离线模拟、容器或 QEMU VM 结果代签，须在目标物理主机按 [hardware-acceptance.md](hardware-acceptance.md) 逐项留证：

- [ ] **真实桌面交互式 PolicyKit 认证弹窗**：在 X11 与 Wayland/Xwayland 桌面会话下由真人测试允许、取消、错误密码与超时，确认 GUI 进程保持普通用户 UID（`com.octool.hwio.policy` 路径）或按预期规范路径匹配 `/usr/bin/octool`（`com.octool.qt.policy` 路径）。
- [ ] **Secure Boot + MOK 固件登记与内核升级**：`mokutil --import` 经真实固件 MokManager 确认、`lockdown` 模式下 `modprobe octool_hwio` 加载成功、内核升级后 DKMS 自动重建与签名。
- [ ] **新旧内核模块实机 MMIO 对拍（`octool_parity` live 模式）**：`/dev/mydev` 与 `/dev/mydev_v2` 实机双读、`v2` trace 完整性通过、`MISMATCH(stable)=0`、`err-parity=0`、`unreadable=0`、`volatile-oob=0`。
- [ ] **多平台实板硬件采样与同次启动归属**：既有 13 项 R7 真机项（6 块主板实机 DMI 路由、6 组实板读回、X870E 独立同次启动证明）以及 R8 新增 Strix Halo / NVL / Force Sensor / Bluetooth 实机验收。
- [ ] **真实硬件写操作、固件争用与独立发行版签收**：经作者确认单位/范围/恢复路径后的实机写入、ACPI/EC/SMBus/I2C 真实争用、休眠与热插拔，以及 AlmaLinux / RHEL 独立实机与 SELinux AVC 审计（不得由 Rocky 或 Ubuntu 推断）。

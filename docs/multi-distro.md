# 多发行版构建、运行时与打包

2026-10-09 现有重构组件的十目标 Linux 兼容适配及自动化验收已完成，验证提交 `88999aa`，分支 `refactor/linux-integration`。
范围为现有重构版的基础信息、原始 MSR/MMIO/PCI、AMD PStates 只读页，以及其运行依赖、
启动器、独立授权辅助程序、polkit 与 DKMS 交付。原版其余调参面板仍未全部恢复。

- [完整云端验证](https://github.com/SkyWalkerAMD/Instrumentum-Superfrequentationis/actions/runs/37923477646)：23/23 成功；Ubuntu20.04/22.04/24.04/26.04、Debian11/12/13、Rocky8/9/10。
- 11 套真实发行版内核在 QEMU 中启动，模块加载、双 CPU 的 HAL/CPUID、设备权限、无效请求及卸载通过。
- EL8 基线与十目标各 17 项 Qt 回归、每目标 28 项 Python 回归通过，无跳过。
- 十目标在无编译器/头文件/DKMS 的环境安装 GUI，实际 pkexec 成功/拒绝/退出清理、无显示诊断、
  受限 CPU、X11/Xwayland 窗口通过；随后安装驱动并验证重装/卸载。核心四环境各 18 个场景组通过。
- [逐目标结果、源码与产物哈希](validation/linux-integration-ci-88999aa.json)；20 份 DEB/RPM、源包与 SHA256SUMS 已保存在
  `dist/linux-integration-88999aa/`，下载/安装方式见 [产物说明](artifacts.md)。

普通用户运行 `octool`，在基础页明确申请硬件授权；`octool --diagnose` 无需显示服务器。
真实主板寄存器操作、交互认证窗口、Secure Boot/MOK、跨版本升级仍按[真机清单](hardware-acceptance.md)验收。
Rocky 的结果不自动等同于 Alma/RHEL；Windows/macOS 目前仅验证核心。
EL8 容器以本地账户测试，移除只在系统启动后可用的 NSS systemd 提供者；变更仅在可丢弃
容器内，前后内容已归档，安装包不修改用户的 NSS。目录账户认证仍需目标环境验收。

以下保留此前研究与验证记录。

当前目标（2026-10-09最新澄清）：**先重构OCTool，再将重构后的版本移植到其他系统**。
先把原包功能落实为可维护、可测试的新源码和清晰的系统接口；跨系统交付使用重构产物。
NVL、CPU、界面与协议研究用于功能实现，原版二进制兼容实验保留为对照资料。

## 0. 整套组件的重构职责与实施顺序

作者进一步指定了原发行包中的 `mylib/`、`octool`、三份 `peter_kernel*.ko`、
`run_lib.sh`、`aptinstalls.sh`、`com.octool.qt.policy` 和 `readme.txt`。
交付目标是重构后的程序、驱动、运行依赖和安装流程配合工作；旧包保留为功能与协议对照。
Windows目录提供界面、接口和行为证据。功能基线从原Linux版整理，两版差异单独核对。
本轮目标已明确为其他 Linux 系统，验收采用下节的十目标 x86_64 Linux 矩阵。
如果随后指定Windows、BSD或ARM，需要另立平台后端与架构验收范围。

2026-10-09直接复核父目录 `octool-linux.zip`：60个文件，其中 `mylib/` 为52个文件，
50个ELF加2个IntxLNK文件；原程序和三份模块哈希与历史样本相同。
逐文件SHA、ELF依赖、vermagic、脚本行号及Windows对照见
[组件输入证据](validation/component-porting-inputs-20261009.json)。未执行包内程序或脚本。

| 原组件 | 已确认输入 | 重构后的职责与现有入口 | 尚须验收 |
|---|---|---|---|
| `octool` | x86-64 ELF；完整源码缺失，已有符号、原指令及界面证据 | 扩展[新Qt工程](../gui/octool.pro)，分离业务核心、系统访问和界面；逐功能恢复行为并修正已证实缺陷 | 功能清单、数据/错误路径、Qt交互与真实硬件；基础窗口通过只覆盖基础版 |
| `mylib/` | 52项，其中两项是IntxLNK普通文件；原依赖未闭合 | 从重构源码建立依赖清单，以[Qt构建基线](qt-sdk.md)和目标包依赖交付 | 每个实际使用的库、ABI、插件、许可及干净系统安装 |
| `peter_kernel.ko` | 内部名peter_kernel，vermagic为6.8.0-94-generic | 继续完善[新模块源码](../port/kmod/octool_hwio.c)与HAL，保留已核对的96字节协议 | 新程序能力协商、请求/应答、错误传播、并发及真机行为 |
| `peter_kernel_old.ko` | 内部名同上，vermagic为6.2.0-20-generic | 与上项归入同一份可按目标内核构建的驱动源码；原样本用于对照 | 头文件API探测、模块符号与内核更新重建 |
| `peter_kernel_new.ko` | 内部名同上，vermagic为6.17.0-14-generic | 同上；Linux由DKMS管理对应内核产物 | 加载、卸载、签名策略和设备权限 |
| `run_lib.sh` | 含47条系统库unlink | 围绕新程序重构启动入口，复用[现有运行包装](../port/runtime/octool)，不替换系统库 | 路径、环境、显示会话与实际依赖 |
| `aptinstalls.sh` | 包名混用、命令粘连、开发依赖重复 | 使用[打包入口](../port/tools/build_packages.py)管理构建与运行依赖，输出DEB/RPM | 完整重构版安装、升级、卸载；当前包仍只含已实现功能 |
| `com.octool.qt.policy` | 旧GUI整体提权配置 | 已接入固定路径的独立硬件辅助程序，普通用户 GUI 明确申请/取消授权 | 自动验证成功/拒绝/退出清理；真实桌面的密码交互和硬件权限仍需真机验收 |
| `readme.txt` | 原版手工复制及系统目录改属主步骤 | 随新源码和安装包重写构建、安装、诊断、升级及卸载说明 | 每一步与重构产物及目标系统实测一致 |

三份ko是同一模块名的不同内核构建，不能从文件名推断跨版本加载。
目标Kbuild需要匹配的配置/头文件，启用modversions时还会核对符号CRC；依据
[Linux外部模块文档](https://docs.kernel.org/kbuild/modules.html)。新程序通过HAL使用新模块，
能力协商与错误应答须按新实现验收。原版[加载握手](legacy-module-handoff.md)和
[错误完成字等待](legacy-mailbox-contract.md)作为旧行为/缺陷证据保存，不是新GUI必须复制的设计。

### 原输入中的依赖与安装问题

运行库方面，原包缺少 `ld-linux-x86-64.so.2` 等10个直接依赖文件；
`libhwloc.so`、`libhwloc.so.15`是44字节IntxLNK记录，目标均为`libhwloc.so.15.6.2`。
不能把这些普通文件直接当Linux软链接。OpenCV三库没有出现在octool的直接DT_NEEDED中，
该事实不足以证明所有动态加载或外部工具路径都不用它们，删包前仍须逐路径核对。
私有库启动可使用匹配加载器的`--library-path`，具体搜索规则见
[ld.so文档](https://man7.org/linux/man-pages/man8/ld.so.8.html)。

提权与运行库需要合并设计：pkexec会清理环境，默认不保留DISPLAY/XAUTHORITY，
其exec.path按完整程序路径匹配，详见[polkit文档](https://polkit.pages.freedesktop.org/polkit/pkexec.1.html)。
因此普通用户下私有库加载成功，不能直接外推到`pkexec octool`成功；
当前诊断脚本的root拒绝不能简单删掉后当正式启动器。原readme要求改变`/usr/bin`及polkit actions
目录所有权的步骤不进入新安装流程，改由系统包安装文件。

### 当前分层

| 层 | 当前实现和职责 | 后续重构 |
|---|---|---|
| 界面 | `gui/`负责控件、输入、展示和任务结果 | Intel Controls、AMD CPU Functions、主板/时序等功能按证据恢复 |
| 业务核心 | 新增`gui/core/amd_pstates.*`：身份/能力判断、一次采样、原始数据与频率解码 | 扩展平台快照、字段解码、配置和多步事务；保留明确错误与未确认字段 |
| 读取接口 | PstateReader只暴露CPUID与MSR读取，数据类型为标准C++，无Qt/OS/驱动依赖 | 各业务能力使用必要的明确接口，地址/CPU标识与事务边界分离 |
| 系统适配 | HardwareService统一校验、串行访问与后端替换；Linux适配器提供HAL、授权socket、动态CPU亲和性与系统信息 | 其他OS实现HardwareBackend及SystemInfo，Windows后端尚未实现 |
| 驱动与交付 | `port/kmod`、`port/hal`和DEB/RPM/DKMS已有基础实现 | 在功能重构通过后进行目标系统适配及完整产物验收 |

PStates增量已接入原Qt页的真实Read once路径，不是仅新增未使用的接口。
核心不读取系统时间、不格式化显示文本、不加载驱动；读取由显式调用发起，失败不消费后端输出。
原频率规则、CPU能力限制、MSR集合、完整64位原始值及逐行错误保持原规格；未增加电压、电流或写入。
新增独立C++回归通过合成读取器覆盖7组场景，编译时不链接Qt/HAL；现有Qt回归继续覆盖界面和HAL接入。
接续增加寄存器核心的 6 个场景组和独立 CMake，`beb10b7` 已在云端四环境通过核心测试，
以及 Linux 23/23 完整矩阵、各目标 13 项 Qt 回归；见[测试与产物证据](validation/refactor-hardware-ci-beb10b7.json)。
Windows/macOS 此时只验证核心可编译/可测试，不代表硬件后端或完整 GUI 已移植。

### Windows参考能帮助哪些接口

本次读取的是作者给定的 `../octool-windows/`，共150个文件。
`Tool.exe`和`Tool_Win7.exe`的SHA与此前参考包一致；其余文件本次生成新SHA清单，
历史记录仅支持文件名/大小比较。较历史清单缺少`WinRing0x64.sys`，未推断原因；
现存`WinRing0.sys`是x86 PE，不能据它断言x64驱动已经齐备。
本次没有找到C/C++/Qt工程或PDB候选；两个平台都仍需面对主程序源码缺失。

| Windows文件的静态证据 | Linux迁移可参考的边界 |
|---|---|
| `WinRing0x64.dll`导出Rdmsr/Wrmsr、Read/WriteIoPort、Read/WritePciConfig、Cpuid及Tx/Px变体 | 对照现有HAL的MSR/端口/PCI/CPU操作；继续核对CPU编号、线程亲和性、宽度与失败返回，不能仅凭同名认定语义一致 |
| `inpoutx64.dll`导出MapPhysToLin、UnmapPhysicalMemory、GetPhysLong/SetPhysLong及端口访问 | 对照MMIO/端口后端的地址、映射生命周期和访问宽度；PE导出并不等于已经证实Tool.exe走该路径 |
| `Qt5Core.dll`版本资源5.12.12.0；Tool.exe导入Qt5组件 | 提供界面组织参考；其Windows Qt运行库不能成为Linux ELF依赖，原Linux程序仍有自身Qt/显示路径 |
| Device/Platform、ControlLib/IntelControlLib和AMI DLL | 记录为Windows厂商后端；先建立实际调用与功能对应，再评估目标系统实现，不能把DLL存在当作跨系统SDK已可用 |

`Tool.exe`还硬导入目录中缺少的`opencv_world4140.dll`；这里只确认参考目录不包含它，
未检查Windows宿主的其他DLL搜索路径，也没有执行程序验证启动结果。
这些发现用于梳理组件依赖，不将Windows驱动IOCTL或DLL直接套进Linux的96字节协议。

### 交付顺序与完成判据

1. 用Linux/Windows输入和截图建立功能、字段、操作及错误路径清单，将已确认/未确认事项关联到实现。
2. 在现有基础版上逐模块重构：纯解码/快照、系统接口、事务、UI和驱动分别实现；每个增量可单独测试。
3. 对照功能清单完成业务与界面回归，处理已知失败路径和并发缺陷；按已有硬件资料验收，未确认语义单独列出。
4. 用重构源码在选定系统构建，适配后端、依赖、驱动、授权和安装包，完成干净系统安装/运行/升级/卸载与硬件验证。

重构完成要求功能覆盖、可构建源码、回归和硬件证据相符；跨系统完成再以目标系统交付结果判定。
现有基础版、PStates核心抽离和十目标基础CI均只是阶段成果，完整重构尚未完成。
复现清单（使用已有`analysis/tools/requirements-reference.txt`环境）：

```sh
python3 analysis/tools/audit-porting-inputs.py --linux-zip ../octool-linux.zip \
  --windows-dir ../octool-windows --previous docs/validation/reference-packages-20260930.json \
  --output build/component-porting-inputs.json
```

## 1. 目标与证据要求

单一矩阵入口是 `port/ci/targets.json`。架构为 x86_64/amd64。
以下为构建矩阵配置。十目标模块/离线测试/DKMS 包生命周期已实测通过；基础版 GUI 已实现。
具体提交、kernel release 和实际状态见 [verification-status.md](verification-status.md)。

| 目标 ID | 构建镜像 | 头文件包 | 无头 GUI 后端 | 包格式 |
|---|---|---|---|---|
| el8 | rockylinux:8 | kernel-devel | Xvfb | rpm + DKMS |
| el9 | rockylinux:9 | kernel-devel | Xvfb | rpm + DKMS |
| el10 | quay.io/rockylinux/rockylinux:10 | kernel-devel | mutter + Xwayland | rpm + DKMS |
| ubuntu20.04 | ubuntu:20.04 | linux-headers-generic | Xvfb | deb + DKMS |
| ubuntu22.04 | ubuntu:22.04 | generic 与 generic-hwe-22.04 | Xvfb | deb + DKMS |
| ubuntu24.04 | ubuntu:24.04 | linux-headers-generic | Xvfb | deb + DKMS |
| ubuntu26.04 | ubuntu:26.04 | linux-headers-generic | mutter + Xwayland | deb + DKMS |
| debian11 | debian:11 | linux-headers-amd64 | Xvfb | deb + DKMS |
| debian12 | debian:12 | linux-headers-amd64 | Xvfb | deb + DKMS |
| debian13 | debian:13 | linux-headers-amd64 | Xvfb | deb + DKMS |

Debian 11/12 的发行基线内核为 5.10/6.1，Debian 13 为 6.12；构建时由各发行版
头文件元包选出实际补丁版本，不能把表里的系列号当作 `KVER`。
来源：[Debian 12 发行说明（同时列出 11）](https://www.debian.org/releases/bookworm/amd64/release-notes/ch-whats-new.en.html)、
[Debian 13 发行说明](https://www.debian.org/releases/trixie/release-notes/whats-new.en.html)。

仓库软件包和镜像 tag 会变化。CI 保存镜像 digest、完整包清单、编译器、glibc、实际
kernel release、modinfo 和构建日志。发布时保存这些 artifacts，并把镜像锁定为已验收 digest；
当前脚本使用发行版 tag 追踪仓库更新，尚不是冻结软件源的可复现发行构建。
已归档发行版的软件源如发生迁移，应按官方 archive/snapshot 地址修订并记录，不能跳过该目标。

## 2. 源码接入

作者确认原 Linux 源码丢失后，已按选择重构基础版 `gui/octool.pro`，详细范围见
[第一阶段](gui-phase1.md)。`port/gui/build.json` 管理以下真实构建输入，后续扩展按实际工程修改：

- `project`：实际 qmake `.pro` 的仓库相对路径。
- `binary`：shadow build 输出目录中的 ELF 相对路径。
- `helper_project` / `helper_binary`：无 Qt 的授权辅助程序，一同在 EL8 构建和检查 ELF 依赖。
- `test_project`：`gui/tests/regression.pro`，每次 GUI 编译后运行离线 Qt 控件/传输回归。
- `qmake_args`：项目所需附加参数，以数组保存，不做 shell 字符串拼接。
- `resources`：需要分发的额外资源路径，当前复制到 `/opt/octool/share/<原路径>`。
  必须根据真实 GUI 的资源查找方式核对后配置。
- `license_file`：新 GUI 的 GPLv2 文件 `gui/LICENSE`，与所链接 HAL 许可一致。
- `window_title_regex`：匹配当前真实主窗口 `OCTool — Hardware information and registers`。

```sh
python3 port/tools/build_gui.py --preflight
```

此检查当前通过；源码或许可证缺失时仍退出 2。普通用户无模块时可查看基础信息，
显式读取失败会显示实际错误，启动不会自动访问未知寄存器。

## 3. 内核构建与探测

```sh
# 在真实目标系统；头文件必须对应运行内核。
sudo apt-get install "linux-headers-$(uname -r)" gcc make libelf-dev  # Debian/Ubuntu
# 或 EL：
sudo dnf install "kernel-devel-$(uname -r)" gcc make elfutils-libelf-devel
make -C port/kmod KDIR="/lib/modules/$(uname -r)/build"
make -C port/tests check hwio_smoke
```

容器中的 `uname -r` 属于宿主机，所以 CI 枚举 `/lib/modules/*/build` 并逐个显式传 `KDIR`。
每棵树必须有 `Module.symvers`，Kbuild/modpost 不允许缺导出符号时只报 warning。
产物的 vermagic 第一项必须等于选定头文件对应的 kernel release。

唯一已知 API 敏感点仍是 `class_create` 参数个数。本轮把固定排版的头文件正则替换为
Kbuild `try-run` 编译探测：先一参数，再二参数，均使用目标内核的 include/编译选项。
两种都失败就报错，不能把损坏头文件或错误编译器误判成旧 API。
这样保留 RHEL 回移植的兼容思路，也覆盖 Debian common/arch 分离头文件布局。
Debian11/12/13 的真实 headers 均已编译通过。探测使用独立 class_create_probe.c，
仅在 Makefile.build 的 C 编译阶段执行，避开 Make 转义及 modpost 无编译器上下文的问题。
EL 容器按 /usr/src/kernels 中的实际配置建立 build 链接；Debian11 使用官方 LTS 结束日快照，
具体原因与修复证据见 [Actions 实测记录](actions-debugging.md)。

DKMS 的源布局保留 `kmod/`、`abi/` 两级目录，模块包装头只引用 canonical ABI。
`port/abi/octool_hwio_abi.h` 和 HAL 头文件与输入包逐字节相同。
HAL C 修复了 CPU 编号被设备令牌覆盖及短传输误报成功；模块只调整非 MMIO 命令的
无效 CPU 处理，返回 EINVAL，不回退到当前 CPU。MMIO 操作码、96 字节请求、邮箱和
MMIO dispatch 不变。修正依据与新 HAL 哈希见 [第一阶段记录](gui-phase1.md)。

编译器按头文件 `CONFIG_GCC_VERSION` 元数据选择已安装的 `gcc-N`，不用内核版本号猜测。
Ubuntu HWE 对应 gcc-N 由 CI bootstrap 安装；本机升级内核时也需保证对应编译器已安装。
这不属于新的内核 API 分支。

EL 的 AppStream 头文件与 BaseOS 内核镜像可能不同步发布。内核 VM 任务在可丢弃容器中
选择两者同时存在的最新版本，记录 `kernel-selection.json` 和实际包清单；不能把一个版本的
模块配另一个版本的内核，也不能在镜像缺失时跳过启动测试。此选择不修改用户系统或 DKMS 安装策略。

## 4. EL8 静态 Qt 发布基线

默认使用 EL8 自带 GCC，避免较新 gcc-toolset 的 libstdc++ 需求传播给旧系统。
Qt 固定为 5.15.18，官方源码 SHA-256 固定在 `build-qt-el8.sh`，仍为 Qt 5.15 系列。
它与原 5.15.2 的 GUI 行为须通过实际源码和窗口测试验证，不能只凭版本号宣称无变化。
来源：[Qt 官方下载与校验值](https://download.qt.io/archive/qt/5.15/5.15.18/single/qt-everywhere-opensource-src-5.15.18.tar.xz.mirrorlist)。

主要构建选项：`-static -no-icu -qt-libjpeg -qt-libpng -qt-zlib -qt-pcre -qt-harfbuzz -qt-tiff -qt-webp`
以及 `-accessibility -dbus-linked -xcb -xcb-xlib -opengl desktop`。
QtBase/Charts/Connectivity/ImageFormats/Svg/Wayland 根据已有二进制分析作为初始 SDK 配置；
后续源码若使用其他 Qt 模块，必须核对真实依赖和许可。基础版只链接 QtBase。
静态 Wayland 插件保留在 SDK 中，但 GUI 通过 `QTPLUGIN.platforms = qxcb qoffscreen`
排除自动导入的 Wayland 插件，避免 EL8 更新后的 wl_proxy_marshal_flags 需求传播到旧系统。
正式窗口走 xcb/Xwayland，offscreen 只用于 Qt 控件回归。
保留 Qt accessibility 和 D-Bus，安装 AT-SPI 运行时，不禁用辅助功能来绕过启动问题。
Qt 的 X11 依赖依据：[Qt 5.15 X11 requirements](https://doc.qt.io/archives/qt-5.15/linux-requirements.html)。

发布 GUI 必须通过：

```sh
python3 port/tools/check_elf.py build/gui-stage/opt/octool/bin/octool-real
```

门禁直接解析 ELF64 的动态依赖和版本需求，不运行输入文件：

- GLIBC 不得高于 2.28；GLIBCXX 不得高于 3.4.25；CXXABI 不得高于 1.3.11。
- 不接受动态 Qt5、ICU、系统 libjpeg/TIFF/WebP、OpenCV 依赖或作者机器的绝对 RPATH。
- 不捆绑 glibc/动态加载器，不创建 `libjpeg.so.8 -> libjpeg.so.62` 这种 ABI 伪装软链。
- 字体、X11/xcb、OpenGL 驱动、D-Bus、hwloc 等由目标包管理器提供。
- native GUI 在每个目标重新链接用于编译回归；**发行包始终使用 EL8 的同一基线 GUI**。
  native GUI 的较高 glibc 需求只记录，不冒充可供 EL8 使用的发行二进制。

GUI staging 必须为空；重复构建请给新的 `--stage` 路径，防止旧库或资源混入发行包。

如果原源码实际需要更新的 C++ 工具链，应先确认最低语言标准，再决定在 EL8 内构建
新编译器并私有捆绑其 libstdc++/libgcc，或其他兼容方式；当前实现不会放宽 ABI 门禁。
EL8 动态依赖仍要在每个目标真实安装后运行 `ldd` 和窗口测试。
Qt/OpenSSL、Bluetooth、打印等具体功能需要源码和真机补充验收，主窗口出现并不验证这些功能。

## 5. Wayland/Xwayland 和冒烟

发布配置采用 Qt xcb，通过 Xwayland 在 Wayland 桌面运行。
RHEL10 移除了 Xorg server，仍支持 Xwayland；不依赖目标机上的 Xorg/Xvfb。
依据：[RHEL10 removed features](https://docs.redhat.com/en/documentation/red_hat_enterprise_linux/10/html/10.0_release_notes/removed-features)。

普通桌面从会话中执行 `octool`。launcher 在未显式设置平台时选择 `xcb`，没有 `DISPLAY`
会给出错误；不会自动改为 offscreen 后假装图形界面正常。
EL10 与 Ubuntu26.04 的无头门禁运行：

```sh
# 在有 X11 开发头文件的目标构建环境编译 CI 检查器；不安装到产品包。
mkdir -p build
cc -std=c11 -O2 -Wall -Wextra -Werror port/ci/window-probe.c -lX11 -o build/window-probe
PROBE="$PWD/build/window-probe"
# 非 root 用户、有可写 HOME；依赖 xwayland-run、mutter、Xwayland、xauth。
bash port/ci/headless-smoke.sh xwayland --probe "$PROBE" --log /tmp/octool-gui.log
# 其余矩阵目标：
bash port/ci/headless-smoke.sh xvfb --probe "$PROBE" --log /tmp/octool-gui.log
```

测试必须找到真实 GUI PID 所属、标题匹配、已映射的窗口，连续保持至少 5 秒。
进程早退、崩溃、窗口缺失、显示服务无法启动均为失败，超时不算成功。
普通用户运行，不挂载设备、不加载模块、不注入假硬件应答。
当前基础版正常主窗口无需硬件权限；访问失败显示实际错误，不伪造传感器值。
CI 通过 OCTOOL_SMOKE_SCREENSHOT 指定路径保存各页窗口截图，正常启动不产生截图。
窗口检查器直接使用 Xlib，兼容 EL10 已不提供 xwininfo 的软件源，检查实际 PID/标题/IsViewable。

## 6. 原生打包

```sh
# 只生成 DKMS 包，不需要 GUI：
python3 port/tools/build_packages.py --format deb --module-only --output dist
python3 port/tools/build_packages.py --format rpm --module-only --output dist
# 发布包（先提供经 EL8 构建并验收的 staging）：
python3 port/tools/build_packages.py --format deb --gui-stage build/gui-stage --output dist
python3 port/tools/build_packages.py --format rpm --gui-stage build/gui-stage --output dist
```

工具复用 `port/packaging/` 的 DKMS conf、udev、MSR modules-load 和 RPM spec。
Debian 的原未完整配置 debhelper 模板已改为明确的 control 模板加 `dpkg-deb`，
这样 Ubuntu20.04 无需不存在的 debhelper-compat13，且两个发行版线共用同一 payload。
`dpkg-shlibdeps` 从最终 GUI 和辅助程序计算共享库依赖；RPM 使用 rpmbuild 自带依赖扫描。
所有 native 打包命令要在对应目标系统/容器执行，不在 Windows 伪造 rpm/deb。

安装文件：`/opt/octool/`（GUI、许可证、资源）、`/usr/bin/octool`（launcher）、
`/usr/src/octool-hwio-<version>/`（DKMS 源码）、`/usr/libexec/octool/`（注册和签名辅助）。
GUI 包另安装 `/opt/octool/bin/octool-hwio-helper`（root 所有、0755、无 SUID）和
`/usr/share/polkit-1/actions/com.octool.hwio.policy`。GUI 强制依赖 pkexec/polkit 运行环境，
DKMS 改为推荐依赖；只查看基础信息时不需要编译器、DKMS 或内核头文件。
设备仍为 `/dev/mydev`，udev 默认 root:root 0600，不授予普通桌面用户硬件写权限。
安装 DKMS 包会注册并构建已安装头文件对应的内核，刷新 depmod 索引后按名称核对版本/vermagic；
失败不得吞掉，未安装头文件会给出具体错误。
容器 CI 另外读取 DKMS installed 状态、vermagic 和 MODULE_VERSION，防止 RPM scriptlet 告警被误当安装成功。
安装过程不自动 modprobe、不卸载旧模块。
RPM 升级使用配对的 `--rpm_safe_upgrade`；同版本包重装强制刷新 DKMS 构建，
初装、同版本重装、卸载再安装已经通过十目标真实事务验证；跨版本升级/内核升级仍需真机验收。
原因与证据见 [Actions 实测记录](actions-debugging.md)。

版本以根目录 `VERSION` 为准；同步变更模块 MODULE_VERSION，并记录日志。
源码归档命令：

```sh
python3 port/tools/make_source.py --require-gui
# dist/octool-2.0.1-src.tar.gz 和对应 .sha256
```

归档排除构建产物、旧 ZIP、签名私钥，统一源码权限和时间元数据。省略 `--require-gui`
仅用于交接尚缺 GUI 的当前源码，不能把这种交接包称作可发布的完整 GUI 源码。
新 GUI RPM 的 License 为 GPL-2.0-only，与 gui/LICENSE 一致；旧二进制许可不变。
GUI release 重打包没有 DWARF，runtime spec 关闭 debug_package，仍保留自动依赖扫描。

### 桌面授权和无显示诊断

普通桌面用户运行 `octool`，在基础页点击 `Authorize hardware access…`，由桌面认证代理
提示管理员认证。GUI 始终保留调用用户身份。只启动固定路径的辅助进程，授权仅持续到当前
连接关闭；取消或认证失败保留原连接。没有代理的精简桌面需要先配置发行版的 polkit 认证代理。
策略的 active/inactive/any 均为 `auth_admin`，没有 `allow_gui`、免认证规则或整套 GUI 提权。
行为与退出码依据 [pkexec 手册](https://polkit.pages.freedesktop.org/polkit/pkexec.1.html)。

辅助进程的私有 socket 只接受固定 64 字节、逐字段校验的请求；它不接受文件路径或 shell 命令。
该格式属于新的进程间协议，没有改变旧设备的 96 字节请求。每次传输限时 10 秒，认证限时 120 秒；
普通空闲连接可保持，部分请求必须在限时内收齐。通信失败关闭连接，不自动重发硬件操作；
写入已发送但应答缺失时，界面提示结果不能确认。内核调用本身的不可中断等待不因用户态超时而保证终止。

无需显示服务器、认证或设备访问即可导出诊断：

```sh
octool --diagnose
```

JSON 包含系统/内核/版本、CPU 型号、在线数量、进程允许的 CPU 列表、亲和性错误、模块/辅助程序
是否存在，以及 `register_access_tested: false`。系统信息和动态 CPU 集合由 Linux 适配层提供；
MSR/PStates 默认使用实际允许的 CPU，CPUID 临时绑定后恢复线程原亲和性。

原输入组件的对应关系：

| 原组件 | 重构后的来源与安装方式 |
|---|---|
| `octool` | `gui/` 的 Qt 界面、`gui/core/` 的功能核心、`gui/platform/` 的 Linux 适配器 |
| `mylib/` | EL8 静态 Qt 与目标包管理器解析的运行依赖；不搬运旧私有 libc/Qt 库 |
| `run_lib.sh` | `port/runtime/octool`，安装到 `/usr/bin/octool` |
| `peter_kernel*.ko` | `port/kmod/` 源码，由 DKMS 针对实际内核编译为 `octool_hwio.ko` |
| `com.octool.qt.policy` | 固定辅助程序专用的 `com.octool.hwio.policy` |
| `aptinstalls.sh` | 目标发行版的 DEB/RPM 依赖与 DKMS 安装流程 |
| `readme.txt` | 本文、安装产物说明和真机验收文档 |

该表说明部署组件替换关系；原 OCTool 的所有平台面板仍未恢复，不能用系统兼容通过替代功能完整性。

## 7. CI 和本地 Linux runner 复现

当前使用用户授权的公开 GitHub 仓库 Actions，见 [GitHub 接入](github-actions.md)。
此前 OpenAI 托管云端的入口核实作为历史保存在 [cloud-access.md](cloud-access.md)。
Linux Docker 环境内的完整执行入口为 `python3 port/ci/run-matrix.py`，
内核先行和证据结构见 [执行指南](cloud-build.md)。该脚本不依赖 GitHub Actions，
也不会自行创建托管云环境。

`.github/workflows/portability.yml` 的 push、PR、手工触发运行：

这里的 Git 仓库根目录应为本源码目录（当前工作区中的 `octool-linux/`），
而非只存放 ZIP 的上一级目录。迁移到已有仓库时，需把本目录内容放到该仓库根，
或按实际布局调整所有 workflow 相对路径。

1. 矩阵校验及 Python 发布门禁测试、ABI/HAL 已审阅哈希检查、文档链接与源码归档一致性检查。
2. 十个独立 kernel job：HAL、loopback、transport、parity selftest、真实 Kbuild/modpost、测试证书签名、
   DKMS 包构建/安装、同版本重装、卸载再安装、installed/vermagic 核对。随后下载同版官方内核，
   在 QEMU TCG 中启动，加载/卸载实际模块，检查设备权限、能力查询、两个 CPU 的 HAL/CPUID 通信
   和无效请求。Ubuntu22.04 还覆盖当前 GA/HWE，十目标共十一套内核。
3. EL8 baseline job：实际 GUI 源码 preflight、静态 Qt SDK、GUI/Qt 控件回归、EL8 ABI 门禁。
   SDK 按 Qt/依赖脚本哈希缓存并校验归档，GUI 每次重编；配方改变使旧 seed/cache 失效。
4. 十个 desktop job：使用 baseline SDK 在各目标重新编 GUI、生成 native rpm/deb；
   第二个全新容器先只装 GUI 并断言没有编译器/DKMS/头文件，检查 ldd、发行/native 窗口、实际
   pkexec 成功/拒绝/退出清理、无显示和受限 CPU 诊断；然后才装工具链和驱动，核对 DKMS 卸载再安装。
5. `gate` 在所有 job 成功时才成功；失败、取消、跳过均不能过门禁。

kernel job 不依赖 GUI baseline，因此 GUI 缺失时仍可收集 Debian 内核和离线测试失败点。
矩阵 `fail-fast: false` 保留所有目标的失败结果；没有 `continue-on-error`。
仓库管理员应把 `portability / gate` 设为受保护分支必需检查。
当前源码目录已配置公开仓库 origin 并多轮实际运行；以验证文档对应 run 的实际结果为准。

Linux Docker 中复现 Debian12 的内核/模块包阶段：

```sh
mkdir -p build/debian12
docker run --rm --init -e OCTOOL_DISPOSABLE_CONTAINER=1 -v "$PWD:/src" -v "$PWD/build/debian12:/out" -w /src \
  debian:12 bash port/ci/in-container.sh kernel debian12
```

替换 image/id 即覆盖其他表中目标。baseline/desktop/runtime 的完整挂载参数见 workflow。
独立 `run-matrix.py` 的 Linux 宿主需提供 QEMU、静态 BusyBox、gcc 和可静态链接的 libc；内核阶段
同样执行 VM 测试。直接运行容器入口只完成容器部分，另执行 `boot-kernels.py` 才包含内核启动。
这些入口会安装软件包，只应在可丢弃的构建容器中执行。
不使用 `--privileged`，不把宿主机 `/lib/modules` 或 `/dev` 挂进容器。
QEMU 测试采用 [直接内核启动](https://www.qemu.org/docs/master/system/linuxboot.html) 和
[newc initramfs](https://docs.kernel.org/driver-api/early-userspace/buffer-format.html)，无网络、无物理硬件透传。
它验证目标内核的实际模块加载和设备通信；真实 MMIO、Secure Boot/MOK、交互密码窗口、物理桌面
权限与超频行为仍需真机验收。Rocky 的结果不自动等同于 Alma/RHEL 的独立验收。

## 8. 原版二进制兼容实验（保留为重构对照）

原版为固定SHA的Ubuntu22.04 ELF，源码已丢失；重构基础版为本仓库gui/和HAL。
下述私有运行库等工作来自此前原版兼容研究，现保存为对照实验。当前交付主线为第0节的重构版本。
既有十目标绿色记录验证基础版的构建、安装和基础界面，不能代替完整功能重构与移植。
原版在EL8/9/10已完成匹配私有运行库装载并显示Qt对话框，但仍是Not supported，主窗口未验收。
以上均为[已归档的历史结果](legacy-el-compatibility.md)，本次尚未新增Linux运行记录。

| 移植层 | 已知障碍/现状 | 接续动作及通过条件 |
|---|---|---|
| 用户态ABI | 原ELF要求GLIBC_2.35、GLIBCXX_3.4.29；直接依赖ICU70/JPEG8等 | 用Ubuntu22对照组检查匹配加载器/私有库在各目标的实际装载；不能只换soname或依赖ldd退出码 |
| 运行库隔离 | EL三目标已验证私有闭包；启动后仍可能动态加载其他库 | 检查--list及/proc/PID/maps，记录宿主混库、字体、Qt插件和外部程序行为；主窗口单独判定 |
| 内核模块 | 新模块/DKMS已有十目标编译/包生命周期记录；原版有自带模块搜索与init_module握手 | 核对目标运行内核、模块vermagic、文件位置、EEXIST、设备握手和失败应答；不使用Ubuntu旧ko代替重编 |
| 权限与策略 | 原程序含iopl/IN/OUT、直接MSR/devmem访问；装私有库不改变这些路径 | 区分设备权限、capability、lockdown、SELinux和硬件不匹配；对应日志能解释失败，不伪装成访问成功 |
| 界面启动 | 原诊断之前仅覆盖EL；不支持提示不是主窗口 | 按矩阵选择Xvfb或Mutter/Xwayland；真实Work Tool窗口连续可见5秒才通过 |
| 安装交付 | RPM/DEB和DKMS已有重构基础版包；原版私有运行库仍是诊断输入 | 原版稳定前不称为完整发行包；后续验证干净系统安装、升级、卸载和依赖隔离 |

实际补齐的准备工作：

- [原版诊断workflow](../.github/workflows/legacy-runtime.yml)现在从同一targets.json选取十目标，默认all，
  可显式选子集。Ubuntu22.04作为源系统对照；不再只硬编码EL8/9/10。
- [显示镜像准备](../port/legacy/prepare-display.sh)适配APT和DNF；先核对发行版/版本/架构，
  只安装显示和诊断依赖，不装内核或驱动。Debian11复用现有CI已登记的签名快照配置。
- [目标路由](../port/legacy/legacy_targets.py)按矩阵决定包查询与显示后端：Ubuntu/Debian用dpkg-query，
  EL用rpm，Ubuntu26.04和EL10使用已有矩阵指定的Xwayland。运行前再次核对/etc/os-release，
  容器宿主内核不会被当成目标发行版内核。
- [原版窗口观察](../port/legacy/smoke.py)为主窗口单独累计连续可见时间，修正错误对话框先显示时借用停留时间的问题。
  unsupported仍为dialog-only且任务失败，原ELF及硬件检测逻辑不改。
- 诊断前置依赖补齐Unicorn，使当前分析测试与portability使用一致的依赖集合；
  新增10项发行版选择、包查询、显示路由、系统不匹配与窗口停留回归。

后续Linux复现（工作流包含本批修改后）：

```sh
# 查看选择结果，本命令不访问设备、不安装依赖。
python3 port/legacy/legacy_targets.py --select ubuntu22.04,el8,debian12
# 沿用已获授权的未发布输入附件；输出仍仅为诊断证据。
gh workflow run legacy-runtime.yml --ref 包含本批修改的分支 \
  -f asset_id=600130240 -f targets=ubuntu22.04,el8,debian12 -f trace_syscalls=true
```

all选择现有十个目标，子集不会自动补入Ubuntu22，对照组需显式包含。镜像文件保留历史名称Containerfile.el，
内部已按TARGET支持Ubuntu/Debian/EL；这不代表新增平台容器已经成功构建。
本地验证记录见[系统迁移准备](validation/distro-porting-local.json)：Windows只能执行逻辑回归/语法/源码检查，
当前未安装可用的Linux Docker/WSL，未执行新容器、实际X显示、发行版安装或真机寄存器访问。

后续如需运行原版对照，应取得同一原ELF在Ubuntu22和目标系统的差异日志，再定位其装载、显示、权限和模块握手。
原版的硬件识别拒绝与发行版兼容失败必须分开；已归档的NVL等软件缺陷也不自动证明由换系统引起。

# R8.2 内核模块 45 函数跨版本适用性、危害与测试矩阵（Linux 6.2 / 6.8 / 6.17）

更新：2026-12-25。对应 [R8 还原计划](r8-recovery-plan.md) 第 4 节及 R8.2a 驱动/HAL 硬化实现，接续 [旧邮箱契约](legacy-mailbox-contract.md)、[模块加载握手](legacy-module-handoff.md)、[模块能力识别](module-capabilities.md)、[PCI/EC 协调](bus-coordination.md) 与 [legacy_quirk 台账](legacy-quirks.md)。

本文档记录三份原版内核模块样本（Linux `6.2` / `6.8` / `6.17`）全部 **45** 个同名定义函数的原件坐标、跨版本差异分类、`legacy_quirk` 危害归类、洁净室产品源码映射与离线/CI 测试覆盖边界。所有原件证据均来自只读静态反汇编与 DWARF-5 元数据核查，**未加载原版 `.ko`，未触碰宿主物理硬件**。

---

## 1. 三份原件样本基线与跨版本总览

三份样本在旧包与新包间逐字节一致，均包含 `peter_kernel.c` 的完整 DWARF-5 调试信息：

| 原样本 | `vermagic` 目标内核 | 字节数 | SHA-256 | `srcversion` | 编译器 | 关键结论 |
|---|---|---:|---|---|---|---|
| `peter_kernel_old.ko` | `6.2.0-20-generic` | 442,312 | `955be8f274f831d77ae259cad45a19ad663f3c62de93c0b565c3d35cc2c8d975` | `20CB101F4098232D252C707` | GCC 12.2.0 | 较早源码版本（约短 200 行）；`class_create` 2 参数；`mem_read64` 单次 64 位读、`mem_read32` 先写 `pt[1]` 后写 `pt[0]` |
| `peter_kernel.ko` | `6.8.0-94-generic` | 495,968 | `4538764d874c39641106f8e3b3d97f0e6a6b02f1d27ba538e79dea1472b4a026` | `598106F2BE0260C240677A8` | GCC 12.3.0 | 1 参数 `class_create`；MMIO 改为单页 `0x1000` 映射并引入 `mem_read64` 拆两笔 `readl` 与 `mem_read32` 先写 `pt[0]` 竞态 |
| `peter_kernel_new.ko` | `6.17.0-14-generic` | 531,808 | `405b5a59b1a80a21e246f9cae90c112a232574978097a0aeaaafb8f71581322f` | `598106F2BE0260C240677A8` | GCC 13.3.0 | **与 6.8 `srcversion` 完全相同，源码语义零差异**；全部字节差异均为内核 6.17 结构体布局、`_noprof` 分配器、栈保护与 GCC 13.3 代码生成差异 |

### 1.1 跨版本差异分类统计（全部 45 个函数）

- **纯源码语义变化（仅 6.2 → 6.8/6.17，6.8 与 6.17 间为 0 项）**：**9 个函数**
  - `mem_read8`、`mem_read16`、`mem_read32`、`mem_read64`（单页对齐重写、移除 `printk`、6.8/6.17 新增 `mem_read64` 拆分 `2×readl`、`mem_read32` `pt[0]` 先于 `pt[1]` 竞态、跨 4 KiB 页 OOB 风险）
  - `mem_write8`、`mem_write16`、`mem_write32`、`mem_write64`（单页对齐重写、跨 4 KiB 页 OOB 风险）
  - `myinit`（`class_create(THIS_MODULE, "chardrv")` → `class_create("chardrv")`）
- **纯内核头文件/ABI/编译器差异（无语义变化）**：**30 个函数**（含 `my_processor_cores` 的 `cpuinfo_x86` 成员重命名 `cpu_core_id (+0x106, u16)` → `topo.core_id (+0xf4, u32)`、6.17 `file->private_data` `0xc8 → 0x18`、`vm_area_struct` 偏移迁移、6.17 `get_page` folio/slab 断言与 `_noprof`、GCC 13.3 UBSAN 边界比较指令 `cmp 0x3e8; jae`）
- **三版未重定位 `.text` 字节完全相同**：**6 个函数**（`cleanup`、`kthread_any`、`vm_close`、`vm_open`、`wait_ec_free`、`wait_obf`）

### 1.2 GUI 侧邮箱调用核对（旧 ELF vs 新 ELF）

新旧 Linux 原版主程序（`44598dc8...` → `75c193b7...`）中全部 **13 个邮箱函数**仅统一平移 `+0xAE30`，4 个全局对象（`kernel_fd`、`kernel_address`、`user_request`、`MY_KMOD_LOADED`）统一平移 `+0x27000`，归一化指令 100% 一致：

- 仅发送 MMIO 操作码 **`0x0a..0x11`**，96 字节 `struct octool_hwio_req` 与 1 页共享邮箱布局不变。
- 全二进制扫描证实新版 ELF **新增 0 个非 MMIO 邮箱调用点**，且 **`0x19`（`amd_read_special_address32` / `0xC0011012`）在旧版与新版 GUI ELF 中均为 0 处引用**。

---

## 2. 兼容分层与多内核源码适配设计

洁净室产品实现严格隔离 **旧 MMIO 邮箱路径** 与 **能力门控扩展路径**：

1. **旧 fops 隔离层**：`read()`、`write()`、`mmap()` 与 MMIO 操作码 `0x0a..0x11` 保留 96 字节请求与 `mbox[0]`/`mbox[1]` 成功布局，不要求旧调用方执行 `ioctl`。错误完成字编码为 `((u64)(u32)rc << 32) | 1`，**绝不清除 errno 伪造成功读数**（旧 GUI 的全 64 位 `done == 1` 轮询缺口记录于 [旧邮箱契约](legacy-mailbox-contract.md)）。
2. **能力协商与扩展隔离层**：`OCTOOL_HWIO_GET_CAPS_V1`（`0x80204f80`，定义于 [octool_hwio_caps.h](../port/abi/octool_hwio_caps.h)）保持只读、定长 32 字节不变；扩展操作码 `0x20..0x60`（含 R8.2a 新增原子分体 EC 操作码 `0x52`/`0x53`）独立于 `0x00..0x19`，未知操作码统一返回显式 `-EINVAL`，`0x19` 显式返回 `-EOPNOTSUPP`。
3. **阶段分离验收（load-ok / caps-ok / map+token-ready / rw-ok）**：HAL [octool_hwio.h](../port/hal/octool_hwio.h) 新增 `hwio_get_diag()` 与 `enum hwio_module_stage`（`HWIO_MOD_OPEN_FAILED` / `HWIO_MOD_CAPS_FAILED` / `HWIO_MOD_MAP_FAILED` / `HWIO_MOD_TOKEN_FAILED` / `HWIO_MOD_READY`），将节点打开、能力查询、邮箱映射、令牌读取与具体寄存器读写结果严格区分。
4. **多内核 6.2 / 6.8 / 6.17 适配（[octool_hwio.c](../port/kmod/octool_hwio.c)）**：
   - `octool_class_create()`：优先遵循 Kbuild 头文件探测宏 `PK_CLASS_CREATE_1ARG` / `PK_CLASS_CREATE_2ARG`（兼容 EL9 `5.14` 等 vendor 回移），回退按 `LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)` 在 6.2（2 参）与 6.8/6.17（1 参）间切换。
   - `octool_vm_flags_set()`：针对 Linux 6.3+（及 RHEL 9.5 `5.14.0-503.11.1.el9_5+`；RHEL 9.4 `5.14.0-427` 尚未回移 `vm_flags_set()`）`vma->vm_flags` 只读化，6.2 与 RHEL <=9.4 使用 `vma->vm_flags |= VM_DONTDUMP | VM_DONTEXPAND`，6.8/6.17 与 RHEL >=9.5 使用 `vm_flags_set(vma, VM_DONTDUMP | VM_DONTEXPAND)`（并支持 Kbuild 探针宏 `PK_HAS_VM_FLAGS_SET`）。
   - `hwio_mmap()` + `kref` VMA 生命周期：拒绝 `len == 0`、`vm_end <= vm_start`、`len > PAGE_SIZE`、`vm_pgoff != 0` 与非 `VM_SHARED` 私有映射；通过 `remap_pfn_range` 与 `hwio_vm_ops`（`open`/`close` 增减 `ctx->ref`）管理邮箱页寿命，彻底消除原版 `vm_fault` 空指针解引用、6.17 `folio_test_slab` 陷阱以及 `release()`/`myexit()` 双重释放。

---

## 3. 全部 45 个函数跨版本适用性、危害与测试覆盖矩阵

表中坐标为 ET_REL 节内偏移与字节大小（格式 `6.2 | 6.8 | 6.17`）。危害分级沿用 [legacy_quirk 台账](legacy-quirks.md) 并区分内核崩溃/挂死风险（`kernel_crash_hazard`、`hang_hazard`、`write_hazard`、`display_only`），**所有危险副作用均严禁移植到真机路径**。

### 3.1 A 组：邮箱、文件操作、`mmap` 与 MMIO（17 个函数）

| # | 原函数名 | 旧操作码 | 原件坐标（6.2 \| 6.8 \| 6.17） | 跨版本差异 | 适用性结论 | 原版 `legacy_quirk` 危害与禁止移植项 | 产品源码映射 | 测试覆盖 |
|---:|---|---|---|---|---|---|---|---|
| 1 | `open` | fops | `.text+0x1040 (496B)` \| `+0x10c0 (637B)` \| `+0x10e0 (655B)` | ABI/编译器（6.8 `random_kmalloc_seed`；6.17 `_noprof` + `file+0x18`） | 洁净室重写（保留 `/dev/mydev` 语义，去除无条件 MMIO 探测） | `kmod_open_unconditional_mmio_and_null_deref` (`kernel_crash_hazard`/`write_hazard`)、`kmod_open_races_and_leaks`、`kmod_open_pdata_type_mismatch_before_read`（硬编码 `ioremap(0xfedc0020)`、无锁 1000 槽越界、每开泄漏 8 KiB） | [octool_hwio.c](../port/kmod/octool_hwio.c): `hwio_open()`（`CAP_SYS_RAWIO`+`CAP_SYS_ADMIN`、`kref_init`、`mutex_init`、零 MMIO 探测） | `kmod-stub-{62,68,617}.bin`, `transport`, `guest-probe` |
| 2 | `read` | fops | `.text+0x1240 (262B)` \| `+0x1350 (262B)` \| `+0x1380 (284B)` | 6.2/6.8 同字节；6.17 ABI (`file+0x18`, fortify) | 洁净室重写（返回 8 字节每打开令牌，兼容 `len=8` 与旧 GUI `len=4096`） | `kmod_read_scaled_offset_oob` (`kernel_crash_hazard`：`info->data + *off` 按 `*off*8` 越界读内核内存)、`kmod_read_nonatomic_slot_allocation` | [octool_hwio.c](../port/kmod/octool_hwio.c): `hwio_read()`（`len < 8` 拒 `-EINVAL`，无 `*off*8` 越界） | `kmod-stub-{62,68,617}.bin`, `transport`, `guest-probe` |
| 3 | `write` | fops | `.text+0x25e0 (410B)` \| `+0x26f0 (410B)` \| `+0x2730 (410B)` | 6.2/6.8 同字节；6.17 栈金丝雀/UBSAN | 洁净室重写（严格校验 96 字节请求长度与 `copy_from_user`） | `kmod_write_unvalidated_userid_and_copy` (`kernel_crash_hazard`：忽略拷贝失败、`len>96` 仍执行 `cmd=0`、任意 `user_id` 越界/跨会话篡改) | [octool_hwio.c](../port/kmod/octool_hwio.c): `hwio_write()`（`len != 96` 拒 `-EINVAL`、`copy_from_user` 拒 `-EFAULT`、`ctx->lock` 串行化） | `kmod-stub-{62,68,617}.bin`, `transport`, `capture-check`, `guest-probe` |
| 4 | `mmap` | fops | `.text+0x5c0 (80B)` \| `+0x5c0 (80B)` \| `+0x5c0 (74B)` | ABI 偏移（`vma`、`file`） | 洁净室硬化（`remap_pfn_range` + 标志位 + `kref`） | 未校验 `len==0`/`>PAGE_SIZE`/`pgoff`/`VM_SHARED`，未设 `VM_DONTDUMP\|VM_DONTEXPAND` | [octool_hwio.c](../port/kmod/octool_hwio.c): `hwio_mmap()` + `octool_vm_flags_set()` | `kmod-stub-{62,68,617}.bin`, `transport`, `capture-check`, `guest-probe` |
| 5 | `release` | fops | `.text+0xf00 (79B)` \| `+0xf80 (79B)` \| `+0xf80 (73B)` | 6.2/6.8 同字节；6.17 `file+0x18` | 洁净室重写（`kref_put` 释放，置空 `private_data`） | `kmod_release_dangling_globals_and_uaf` (`kernel_crash_hazard`：悬挂全局指针、与在途 kthread 竞态、与 `myexit` 双重释放) | [octool_hwio.c](../port/kmod/octool_hwio.c): `hwio_release()` + `hwio_ctx_release()` | `kmod-stub-{62,68,617}.bin`, `transport` |
| 6 | `vm_open` | `vm_ops` | `.text+0x590 (31B)` \| `+0x590 (31B)` \| `+0x590 (31B)` | 三版未重定位字节完全一致 | 洁净室替换（接入 `kref_get` 引用计数） | 原版仅打印日志，无引用计数保护（`fork` 后关闭 fd 触发 UAF） | [octool_hwio.c](../port/kmod/octool_hwio.c): `hwio_vma_open()` | `kmod-stub-{62,68,617}.bin` |
| 7 | `vm_close` | `vm_ops` | `.text+0x560 (31B)` \| `+0x560 (31B)` \| `+0x560 (31B)` | 三版未重定位字节完全一致 | 洁净室替换（接入 `kref_put` 并清空 `vm_private_data`） | 原版仅打印日志，不释放 `vm_fault` 获取的页引用 | [octool_hwio.c](../port/kmod/octool_hwio.c): `hwio_vma_close()` | `kmod-stub-{62,68,617}.bin` |
| 8 | `vm_fault` | `vm_ops` | `.text+0xf60 (200B)` \| `+0xfe0 (197B)` \| `+0xfe0 (225B)` | ABI（`PG_head`、6.17 `folio_test_slab`） | 无需保留（被 `remap_pfn_range` 取代） | 空页 fallthrough 调 `get_page(NULL)`、`info->data==NULL` 返回 0 致 `finish_fault` oops、与 `free_pages` 引用失衡 | [octool_hwio.c](../port/kmod/octool_hwio.c): `hwio_mmap()` 使用 `remap_pfn_range()`（零 `vm_fault` 路径） | `kmod-stub-{62,68,617}.bin` |
| 9 | `parse_user_request` | 分派器 | `.text+0x1c30 (2452B)` \| `+0x1d40 (2452B)` \| `+0x1d80 (2457B)` | 6.2/6.8 同字节；6.17 BST 支点/UBSAN | 洁净室同步分派（禁止按请求创建 kthread，未知码显式报错） | `0x02/0x03/0x13` 缺少 `IS_ERR` 检查致 `wake_up_process(ERR_PTR)` oops；`0x12` 仅判 `-ENOMEM`；未知码 `>=0x1a` 静默永久挂死 | [octool_hwio.c](../port/kmod/octool_hwio.c): `dispatch()`（同步执行、显式 `-EINVAL`/`-EOPNOTSUPP`、`smp_wmb()` 发布） | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 10 | `mem_read8` | `0x10` | `.text+0xc10 (152B)` \| `+0xc10 (147B)` \| `+0xc10 (147B)` | **语义变化 6.2→6.8/6.17**（单页重写、去 `printk`） | 保留旧线协议 `0x10`，硬化边界与发布顺序 | 无 `ioremap` 空指针检查、无写屏障 | [octool_hwio.c](../port/kmod/octool_hwio.c): `mmio_read(phys, 1)` + `mmio_map_bounds()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport`, `octool_parity` |
| 11 | `mem_read16` | `0x0e` | `.text+0xb60 (152B)` \| `+0xb60 (148B)` \| `+0xb60 (148B)` | **语义变化 6.2→6.8/6.17** | 保留旧线协议 `0x0e`，跨页映射 2 页防 OOB | 无 `ioremap` 空指针检查；6.8/6.17 在 `phys&0xfff==0xfff` 时跨页越界缺页 | [octool_hwio.c](../port/kmod/octool_hwio.c): `mmio_read(phys, 2)` + `mmio_map_bounds()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport`, `octool_parity` |
| 12 | `mem_read32` | `0x0c` | `.text+0xab0 (150B)` \| `+0xab0 (154B)` \| `+0xab0 (154B)` | **语义变化 6.2→6.8/6.17**（6.8/6.17 错序） | 保留旧线协议 `0x0c`，固定先写 `pt[1]` + `smp_wmb()` 再写 `pt[0]` | `kmod_mem_read32_done_before_result` (`display_only`/SMP 竞态：6.8/6.17 先置 `pt[0]=1` 后写 `pt[1]`；跨页 OOB；无空检查) | [octool_hwio.c](../port/kmod/octool_hwio.c): `mmio_read(phys, 4)` + `dispatch()` `smp_wmb()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport`, `capture-check`, `octool_parity` |
| 13 | `mem_read64` | `0x0a` | `.text+0xa00 (145B)` \| `+0xa00 (156B)` \| `+0xa00 (156B)` | **语义变化 6.2→6.8/6.17**（6.8/6.17 拆 `2×readl`） | 保留旧线协议 `0x0a`，坚持单次 64 位 `readq()` 与跨页保护 | `kmod_mem_read64_split_readl` (`display_only`/硬件总线撕裂：6.8/6.17 拆为两次 32 位 `readl`；跨页 OOB；无空检查) | [octool_hwio.c](../port/kmod/octool_hwio.c): `mmio_read(phys, 8)` 单次 `readq()` + `mmio_map_bounds()` | `kmod-stub-{62,68,617}.bin`（断言 `readq==1 && readl==0`）, `loopback`, `transport`, `octool_parity` |
| 14 | `mem_write8` | `0x11` | `.text+0xe70 (125B)` \| `+0xed0 (146B)` \| `+0xed0 (146B)` | **语义变化 6.2→6.8/6.17**（6.2 过映射 4B） | 保留旧线协议 `0x11`，严格边界与空检查 | 无 `ioremap` 空指针检查 | [octool_hwio.c](../port/kmod/octool_hwio.c): `mmio_write(phys, 1)` | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 15 | `mem_write16` | `0x0f` | `.text+0xde0 (126B)` \| `+0xe20 (147B)` \| `+0xe20 (147B)` | **语义变化 6.2→6.8/6.17** | 保留旧线协议 `0x0f`，跨页安全映射 | 6.8/6.17 跨页 OOB；无空检查 | [octool_hwio.c](../port/kmod/octool_hwio.c): `mmio_write(phys, 2)` | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 16 | `mem_write32` | `0x0d` | `.text+0xd50 (125B)` \| `+0xd70 (145B)` \| `+0xd70 (145B)` | **语义变化 6.2→6.8/6.17** | 保留旧线协议 `0x0d`，跨页安全映射 | 6.8/6.17 跨页 OOB；无空检查 | [octool_hwio.c](../port/kmod/octool_hwio.c): `mmio_write(phys, 4)` | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 17 | `mem_write64` | `0x0b` | `.text+0xcc0 (125B)` \| `+0xcc0 (145B)` \| `+0xcc0 (145B)` | **语义变化 6.2→6.8/6.17** | 保留旧线协议 `0x0b`，单次 `writeq()` + 跨页安全映射 | 6.8/6.17 跨页 OOB；无空检查 | [octool_hwio.c](../port/kmod/octool_hwio.c): `mmio_write(phys, 8)` | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |

### 3.2 B 组：初始化/退出、线程、CPU、MSR、端口、PCI、EC 与 AMD 特殊读（28 个函数）

| # | 原函数名 | 旧操作码 | 原件坐标（6.2 \| 6.8 \| 6.17） | 跨版本差异 | 适用性结论 | 原版 `legacy_quirk` 危害与禁止移植项 | 产品源码映射 | 测试覆盖 |
|---:|---|---|---|---|---|---|---|---|
| 18 | `myinit` | `init_module` | `.init.text+0x10 (330B)` \| `+0x10 (316B)` \| `+0x10 (316B)` | **内核 API 6.2→6.8/6.17**（`class_create` 2→1 参） | 洁净室重写（纯设备注册，加载时零硬件访问） | `kmod_myinit_unconditional_fch_mmio_and_null_deref` (`kernel_crash_hazard`：`insmod` 时硬编码 `ioremap(0xfed80000)` 并空指针落入读循环)、`kmod_myinit_null_instead_of_is_err` | [octool_hwio.c](../port/kmod/octool_hwio.c): `hwio_init()` + `octool_class_create()` | `kmod-stub-{62,68,617}.bin`（含 4 级失败回滚 + 变异测试）, CI Kbuild/`boot-kernels.py` |
| 19 | `myexit` | `cleanup_module` | `.exit.text+0x10 (234B)` \| `+0x10 (234B)` \| `+0x10 (234B)` | 6.2/6.8 同字节；6.17 UBSAN | 洁净室重写（对称卸载，零 `kfree(page)` 双重释放） | `kmod_myexit_double_free_wrong_allocator` (`kernel_crash_hazard`：对已 `free_pages` 的页再次 `kfree` 引发 slab 崩溃) | [octool_hwio.c](../port/kmod/octool_hwio.c): `hwio_exit()` | `kmod-stub-{62,68,617}.bin`, CI `boot-kernels.py` |
| 20 | `cleanup` | 内部 | `.text+0x1360 (103B)` \| `+0x1470 (103B)` \| `+0x14b0 (103B)` | 三版未重定位字节完全一致 | 由 `hwio_init` 错误标签与 `hwio_exit` 洁净室替代 | `class_create` 返回 `ERR_PTR` 时误调 `class_destroy(ERR_PTR)` | [octool_hwio.c](../port/kmod/octool_hwio.c): `hwio_init()` `err_*` 标签 & `hwio_exit()` | `kmod-stub-{62,68,617}.bin` |
| 21 | `kthread_any` | 内部（内联） | `.text+0x1a50 (110B)` \| `+0x1b60 (110B)` \| `+0x1ba0 (110B)` | 三版未重定位字节完全一致 | 废弃（由同步分派取代） | 每次请求创建并泄漏退出态线程，创建失败时调用方永久挂死 | [octool_hwio.c](../port/kmod/octool_hwio.c): `dispatch()` 同步执行 | `kmod-stub-{62,68,617}.bin` |
| 22 | `my_processor_cores` | `0x18` | `.text+0xc0 (173B)` \| `+0xc0 (172B)` \| `+0xc0 (172B)` | 头文件字段（6.2 `cpu_core_id` → 6.8/6.17 `topo.core_id`） | 由扩展码 `0x60` 返回 `num_online_cpus()`（核拓扑用户态无特权可读 sysfs） | 超过 1020 CPU 溢出 4 KiB 邮箱；未用 `for_each_online_cpu` 热插拔空洞失效 | [octool_hwio.c](../port/kmod/octool_hwio.c): `OCTOOL_OP_CPU_CORES` (`0x60`)；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_cpu_cores()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `guest-probe` |
| 23 | `RdCpuid` | 内部（内联 `0x12`） | `.text+0x18c0 (194B)` \| `+0x19d0 (194B)` \| `+0x1a10 (194B)` | 6.2/6.8 同字节；6.17 UBSAN | 由 `smp_call_function_single` + `cpu_online()` 取代 | 仅检查 `==-ENOMEM`，离线/越界 CPU 返回 `-EINVAL` 传入 `wake_up_process` 致 oops；`<5.17` 缺 `kthread_create_on_cpu` | [octool_hwio.c](../port/kmod/octool_hwio.c): `dispatch()` CPU 在线校验 + `smp_call_function_single` | `kmod-stub-{62,68,617}.bin`, `guest-probe` |
| 24 | `RdCpuid_kernel` | `0x12` | `.text+0x180 (140B)` \| `+0x180 (140B)` \| `+0x180 (140B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x23` (`OCTOOL_OP_CPUID`) 洁净室替代 | `kmod_cpuid_uninitialized_subleaf` (`display_only`：未初始化 `ECX` 子叶导致 `0x04/0x07/0x0B/0x1F` 返回随机垃圾) | [octool_hwio.c](../port/kmod/octool_hwio.c): `do_cpuid()` (`cpuid_count(leaf, sub)`)；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_cpuid()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport`, `guest-probe` |
| 25 | `Rdtsc` | 内部（内联 `0x13`） | `.text+0x19a0 (145B)` \| `+0x1ab0 (145B)` \| `+0x1af0 (145B)` | 6.2/6.8 同字节；6.17 UBSAN | 由 `smp_call_function_single` + `cpu_online()` 取代 | 零 `IS_ERR` 检查，离线 CPU 直接 oops | [octool_hwio.c](../port/kmod/octool_hwio.c): `dispatch()` `OCTOOL_OP_RD_TSC` (`0x22`) | `kmod-stub-{62,68,617}.bin` |
| 26 | `Rdtsc_kernel` | `0x13` | `.text+0x220 (98B)` \| `+0x220 (98B)` \| `+0x220 (98B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x22` (`OCTOOL_OP_RD_TSC`) + Kbuild TSC 探测替代 | 依赖 `kthread_create_on_cpu` 不兼容旧内核 | [octool_hwio.c](../port/kmod/octool_hwio.c): `do_rdtsc()`；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_rdtsc()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 27 | `RdmsrTx` | 内部（内联 `0x02`） | `.text+0x1ad0 (145B)` \| `+0x1be0 (145B)` \| `+0x1c20 (145B)` | 6.2/6.8 同字节；6.17 UBSAN | 由 `rdmsr_safe_on_cpu` + `cpu_online()` 取代 | 零 `IS_ERR` 检查，离线/非法 CPU 触发 `wake_up_process(ERR_PTR)` oops | [octool_hwio.c](../port/kmod/octool_hwio.c): `OCTOOL_OP_RD_MSR` (`0x20`) | `kmod-stub-{62,68,617}.bin`, `transport` |
| 28 | `RdmsrTx_kernel` | `0x02` | `.text+0x1460 (106B)` \| `+0x1570 (106B)` \| `+0x15b0 (106B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x20` (`rdmsr_safe_on_cpu`) 替代 | 裸 `rdmsr` 无异常表保护，非法 MSR 直接 ring-0 `#GP` oops (`kernel_crash_hazard`) | [octool_hwio.c](../port/kmod/octool_hwio.c): `OCTOOL_OP_RD_MSR`；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_rdmsr()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 29 | `WrmsrTx` | 内部（内联 `0x03`） | `.text+0x1b80 (145B)` \| `+0x1c90 (145B)` \| `+0x1cd0 (145B)` | 6.2/6.8 同字节；6.17 UBSAN | 由 `wrmsr_safe_on_cpu` + `cpu_online()` 取代 | 零 `IS_ERR` 检查致 oops | [octool_hwio.c](../port/kmod/octool_hwio.c): `OCTOOL_OP_WR_MSR` (`0x21`) | `kmod-stub-{62,68,617}.bin`, `transport` |
| 30 | `WrmsrTx_kernel` | `0x03` | `.text+0x13e0 (107B)` \| `+0x14f0 (107B)` \| `+0x1530 (107B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x21` (`wrmsr_safe_on_cpu`) 替代 | 裸 `wrmsr` 无异常表保护，写只读/非法 MSR 直接 `#GP` oops (`kernel_crash_hazard`/`write_hazard`) | [octool_hwio.c](../port/kmod/octool_hwio.c): `OCTOOL_OP_WR_MSR`；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_wrmsr()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 31 | `read_msr` | `0x00` | `.text+0x460 (106B)` \| `+0x460 (106B)` \| `+0x460 (106B)` | 6.2/6.8 同字节；6.17 UBSAN | 合并到显式目标 CPU 的 `OCTOOL_OP_RD_MSR` (`0x20`) | 任意 CPU 裸 `rdmsr` 易 `#GP` 且不保证目标核 | [octool_hwio.c](../port/kmod/octool_hwio.c): `OCTOOL_OP_RD_MSR` | `kmod-stub-{62,68,617}.bin`, `loopback` |
| 32 | `write_msr` | `0x01` | `.text+0x4e0 (107B)` \| `+0x4e0 (107B)` \| `+0x4e0 (107B)` | 6.2/6.8 同字节；6.17 UBSAN | 合并到显式目标 CPU 的 `OCTOOL_OP_WR_MSR` (`0x21`) | 任意 CPU 裸 `wrmsr` 可能误写错误处理器并 `#GP` (`write_hazard`/`kernel_crash_hazard`) | [octool_hwio.c](../port/kmod/octool_hwio.c): `OCTOOL_OP_WR_MSR` | `kmod-stub-{62,68,617}.bin`, `loopback` |
| 33 | `ReadIoPortByte` | `0x04` | `.text+0x2a0 (95B)` \| `+0x2a0 (95B)` \| `+0x2a0 (95B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x30` (`OCTOOL_OP_IN_8`) 替代（并扩充 32 位 `0x32`） | 无权限检查 | [octool_hwio.c](../port/kmod/octool_hwio.c): `OCTOOL_OP_IN_8`；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_io_read()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `port-thread` |
| 34 | `ReadIoPortWord` | `0x06` | `.text+0x310 (96B)` \| `+0x310 (96B)` \| `+0x310 (96B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x31` (`OCTOOL_OP_IN_16`) 替代 | 无权限检查 | [octool_hwio.c](../port/kmod/octool_hwio.c): `OCTOOL_OP_IN_16`；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_io_read()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `port-thread` |
| 35 | `WriteIoPortByte` | `0x05` | `.text+0x380 (93B)` \| `+0x380 (93B)` \| `+0x380 (93B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x33` (`OCTOOL_OP_OUT_8`) 替代（并扩充 32 位 `0x35`） | 无权限检查 (`write_hazard`) | [octool_hwio.c](../port/kmod/octool_hwio.c): `OCTOOL_OP_OUT_8`；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_io_write()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `port-thread` |
| 36 | `WriteIoPortWord` | `0x07` | `.text+0x3f0 (94B)` \| `+0x3f0 (94B)` \| `+0x3f0 (94B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x34` (`OCTOOL_OP_OUT_16`) 替代 | 无权限检查 (`write_hazard`) | [octool_hwio.c](../port/kmod/octool_hwio.c): `OCTOOL_OP_OUT_16`；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_io_write()` | `kmod-stub-{62,68,617}.bin`, `loopback`, `port-thread` |
| 37 | `rdpci_function` | `0x08` | `.text+0x620 (470B)` \| `+0x620 (470B)` \| `+0x620 (470B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x40` (`OCTOOL_OP_PCI_RD`) 通过内核 PCI 核心覆盖常规 (`0..0xff`) 与 PCIe 扩展配置区 (`0x100..0xfff`) | `kmod_rdpci_extended_missing_in_and_off_by_one_ecam` (`display_only`/`kernel_crash_hazard`：漏 `in 0xcfc` 致 Intel 分支死代码，回退基址 `0xdfffffff` 错位 -1 字节)、`kmod_pci_unlocked_cf8_cfc` (`write_hazard`) | [octool_bus_access.h](../port/kmod/octool_bus_access.h): `octool_pci_access()`（校验 `pdev->cfg_size` 与自然对齐，`pci_cfg_access_trylock`）；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_pci_read()` | `bus-acpi`, `bus-noacpi`, `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 38 | `wrpci_function` | `0x09` | `.text+0x810 (467B)` \| `+0x810 (467B)` \| `+0x810 (467B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x41` (`OCTOOL_OP_PCI_WR`) 通过内核 PCI 核心安全支持 `0..0xfff` | `kmod_wrpci_extended_decimal_ecam_and_off_by_one` (`write_hazard`/`kernel_crash_hazard`：Intel 路径用十进制乘数 `10^6/32000/4000`，AMD 路径用 `0xdfffffff`，写坏任意物理地址) | [octool_bus_access.h](../port/kmod/octool_bus_access.h): `octool_pci_access()`；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_pci_write()` | `bus-acpi`, `bus-noacpi`, `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 39 | `wait_ec_free` | 内部 | `.text+0x14e0 (73B)` \| `+0x15f0 (73B)` \| `+0x1630 (73B)` | 三版未重定位字节完全一致 | 废弃裸 `0x66` 死等；生产走 ACPI EC 超时，另提供有界状态轮询辅助契约 | `kmod_wait_ec_free_inline_asm_clobber_infinite_loop` (`hang_hazard`：内联汇编破坏 `eax` 计数器，IBF 置位或浮空总线 `0xFF` 时内核线程 100% 永久挂死，且返回 `void`) | [octool_bus_access.h](../port/kmod/octool_bus_access.h): `octool_ec_normalize_errno()` (`-ETIME -> -ETIMEDOUT`) + `octool_ec_wait_ibf_clear()`（浮空 `0xFF -> -ENODEV`，超限 `-ETIMEDOUT`） | `bus-acpi`, `bus-noacpi`, `kmod-stub-{62,68,617}.bin` |
| 40 | `wait_obf` | 内部 | `.text+0x16c0 (80B)` \| `+0x17d0 (80B)` \| `+0x1810 (80B)` | 三版未重定位字节完全一致 | 废弃裸 `0x66/0x62` 死等；生产走 ACPI EC，另提供有界 OBF 辅助契约 | `kmod_wait_obf_inline_asm_clobber_infinite_loop` (`hang_hazard`/`display_only`：OBF=0 永久挂死；无 EC 浮空 `0xFF` 误判就绪并伪造返回 `0xFF`) | [octool_bus_access.h](../port/kmod/octool_bus_access.h): `octool_ec_wait_obf_set()`（浮空 `0xFF -> -ENODEV`，超限 `-ETIMEDOUT`） | `bus-acpi`, `bus-noacpi` |
| 41 | `Read_ECRAM` | `0x14` | `.text+0x1720 (152B)` \| `+0x1830 (152B)` \| `+0x1870 (152B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x50` (`OCTOOL_OP_EC_RD`) 经 ACPI `ec_read()` + `octool_ec_lock` 替代 | 无锁抢占系统 `acpi_ec` 端口 `0x62/0x66`，继承挂死与假 `0xFF` | [octool_bus_access.h](../port/kmod/octool_bus_access.h): `octool_ec_access()`；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_ec_read()` | `bus-acpi`, `bus-noacpi`, `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 42 | `Read_ECRAM_BYTE` | `0x16` | `.text+0x17d0 (216B)` \| `+0x18e0 (216B)` \| `+0x1920 (216B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x52` (`OCTOOL_OP_EC_BANK_RD`) 在 `octool_ec_lock` 下原子执行 `ec_write(0xFF, bank)` + `ec_read(addr)` | 无锁写 `0xFF` 分体选择寄存器，与系统 ACPI EC 竞态且选体失败后仍继续读取；继承挂死 | [octool_bus_access.h](../port/kmod/octool_bus_access.h): `octool_ec_bank_access()`（选体失败立即中止，绝不跨体错读）；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_ec_bank_read()` | `bus-acpi`, `bus-noacpi`, `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 43 | `Write_ECRAM` | `0x15` | `.text+0x1540 (144B)` \| `+0x1650 (144B)` \| `+0x1690 (144B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x51` (`OCTOOL_OP_EC_WR`) 经 ACPI `ec_write()` + `octool_ec_lock` 替代 | 无锁裸端口写 (`write_hazard`/`hang_hazard`) | [octool_bus_access.h](../port/kmod/octool_bus_access.h): `octool_ec_access()`；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_ec_write()` | `bus-acpi`, `bus-noacpi`, `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 44 | `Write_ECRAM_BYTE` | `0x17` | `.text+0x15e0 (208B)` \| `+0x16f0 (208B)` \| `+0x1730 (208B)` | 6.2/6.8 同字节；6.17 UBSAN | 由扩展码 `0x53` (`OCTOOL_OP_EC_BANK_WR`) 在 `octool_ec_lock` 下原子执行 `ec_write(0xFF, bank)` + `ec_write(addr, val)` | 无锁分体写 (`write_hazard`/`hang_hazard`)；选体失败仍写错误分体 | [octool_bus_access.h](../port/kmod/octool_bus_access.h): `octool_ec_bank_access()`；[octool_hwio.c (HAL)](../port/hal/octool_hwio.c): `hwio_ec_bank_write()` | `bus-acpi`, `bus-noacpi`, `kmod-stub-{62,68,617}.bin`, `loopback`, `transport` |
| 45 | `amd_read_special_address32` | `0x19` | `.text+0x10 (149B)` \| `+0x10 (149B)` \| `+0x10 (149B)` | 6.2/6.8 同字节；6.17 UBSAN | **明确不暴露（`OCTOOL_LEGACY_UNEXPOSED_AMD_SPECIAL` → `-EOPNOTSUPP`）**；原版新旧 GUI ELF 均 **0 次调用** | `kmod_amd_special_rdmsr_unprotected_gp` (`kernel_crash_hazard`/`write_hazard`：裸 `rdmsr 0xC0011012` 携带 `RBX=addr, RSI=0`，无 `_ASM_EXTABLE`，在 Intel 或不支持的 AMD 平台直接引发 ring-0 `#GP` 内核 oops) | [octool_hwio.c](../port/kmod/octool_hwio.c): `case OCTOOL_LEGACY_UNEXPOSED_AMD_SPECIAL: rc = -EOPNOTSUPP;`（显式文档说明与拒绝） | `kmod-stub-{62,68,617}.bin`, `loopback` |

---

## 4. 离线验证范围 vs 需内核头文件 CI / 真机签收项

### 4.1 已离线实测覆盖（无真机硬件、无内核模块加载）

在隔离的离线 Ubuntu 24.04 QEMU 虚拟机中，使用 **GCC 13.3.0** 以 `-Wall -Wextra -Werror` 以及 **`-fsanitize=address,undefined -fno-sanitize-recover=all`** 双模式实编并执行：

1. **生产驱动多内核模拟编译与运行时契约测试**（`port/tests/kmod_stub_test.c` 直接 `#include "../kmod/octool_hwio.c"`）：
   - `kmod-stub-62.bin`：强制 2 参 `class_create(owner, name)`、可写 `vma->vm_flags`、无 `vm_flags_set`、`file.private_data=+0xc8`。
   - `kmod-stub-68.bin`：强制 1 参 `class_create(name)`、`const vm_flags` + `vm_flags_set()`、`file.private_data=+0xc8`。
   - `kmod-stub-617.bin`：强制 1 参 `class_create(name)`、`const vm_flags` + `vm_flags_set()`、`file.private_data=+0x18`、6.17 `_noprof` 分配宏。
   - **变异负例门禁**：向 6.2 注入 1 参宏、向 6.8/6.17 注入 2 参宏、向 6.8/6.17 注入直接 `vma->vm_flags |=`、向 6.2 注入 `vm_flags_set()` 均确认**编译失败**；6.17 `CONFIG_ACPI=0` 确认**编译通过**。
2. **生产总线适配器测试**（`bus-acpi`、`bus-noacpi`，直接编译 [octool_bus_access.h](../port/kmod/octool_bus_access.h)）：覆盖 PCIe `0x100..0xfff` 与 `pdev->cfg_size` 边界、`octool_ec_lock` 串行化分体 EC 读写与选体失败即中止、`-ETIME -> -ETIMEDOUT` 归一化、以及 `octool_ec_wait_ibf_clear` / `octool_ec_wait_obf_set` 有界超时与浮空总线 `0xFF -> -ENODEV`。
3. **HAL 与传输契约测试**（`port/hal/liboctool_hwio.a`、`loopback`、`transport`、`port-thread`、`octool_parity --selftest`、`capture-check`）：覆盖正常、截断读写、超时（`-ETIMEDOUT`）、权限拒绝（`-EPERM`/`-EACCES`）、未知/未暴露命令（`-EINVAL`/`-EOPNOTSUPP`）、`hwio_get_diag()` 阶段分离、跨页 MMIO、以及所有失败路径下的 `munmap`/`close` 零泄漏清理。

### 4.2 未运行，等内核头文件 VM / CI 与真机验收

以下项目**不能**由离线用户态 stub 替代，明确留待 CI 或配备对应头文件的隔离内核环境签收：

- **真实 Kbuild `.ko` 编译与 `modpost`**（`port/ci/build-kernels.sh`）：针对真实 `linux-headers-6.2*`、`6.8*`、`6.17*` 及 EL7–EL10 / Debian 11–13 / Ubuntu 20.04–26.04 全矩阵头文件（当前离线基础镜像不含 `/usr/src/linux-headers-*`）。
- **真实内核生命周期与重复加载探针**（`port/ci/boot-kernels.py`、`port/ci/guest-probe.c`、`analysis/tools/test-kmod-eexist.sh`）：真实 `insmod` → `EEXIST` → `OCTOOL_HWIO_GET_CAPS_V1` → `rmmod` 卸载及 `/dev/mydev` 清理。
- **Secure Boot / MOK 签名加载与 lockdown 实测**。
- **目标主板真实硬件 PCIe 扩展配置区、ACPI EC 分体寄存器及旧/新模块 MMIO live 对拍**（按 [实机验收清单](hardware-acceptance.md) 逐项签收）。

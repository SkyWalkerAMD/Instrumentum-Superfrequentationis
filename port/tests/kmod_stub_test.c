// SPDX-License-Identifier: GPL-2.0
/*
 * kmod_stub_test.c - Compiles and executes the ACTUAL production
 * port/kmod/octool_hwio.c against simulated Linux 6.2, 6.8, and 6.17 kernel
 * API profiles (verifying compile-time multi-kernel ABI guards AND runtime
 * contracts for init/exit, open/release, mmap/VMA refcounting, read/write,
 * ioctl GET_CAPS_V1, MMIO page-boundary/readq/smp_wmb ordering, MSR/CPUID/TSC,
 * Port I/O, PCIe extended config space, atomic banked EC RAM, and explicit
 * rejection of unknown & intentionally unexposed 0x19 opcodes).
 */
#define __KERNEL__ 1
#include "octool_kmod_stub_env.h"
#include "../kmod/octool_hwio.c"

_Static_assert(sizeof(struct octool_hwio_req) == 96, "request wire size must be 96 bytes");
_Static_assert(sizeof(struct octool_hwio_caps) == 32, "caps V1 wire size must be 32 bytes");
_Static_assert(OCTOOL_HWIO_GET_CAPS_V1 == 0x80204f80UL, "caps V1 ioctl number fixed");
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
_Static_assert(offsetof(struct file, private_data) == 0x18, "6.17 struct file layout model");
#else
_Static_assert(offsetof(struct file, private_data) == 0xc8, "6.2/6.8 struct file layout model");
#endif

static void reset_stub(void)
{
	assert(STUB.chrdev_active == 0 && STUB.cdev_active == 0 &&
	       STUB.class_active == 0 && STUB.device_active == 0);
	assert(STUB.kzalloc_live == 0 && STUB.page_live == 0 &&
	       STUB.ioremap_active == 0 && STUB.pci_refs == 0 && !STUB.pci_locked);
	memset(&STUB, 0, sizeof(STUB));
	STUB.cap_mask = (1U << CAP_SYS_RAWIO) | (1U << CAP_SYS_ADMIN);
	STUB.boot_cpu.x86_phys_bits = 48;
	STUB.nr_cpus = 4;
	STUB.online_mask = 0x0bU; /* CPUs 0, 1, 3 online; CPU 2 offline */
	STUB.pci_cfg_size = 4096;
	STUB.tsc_value = 0x0123456789abcdefULL;
	allow_unpriv = false;
}

static u64 submit_req(struct file *f, struct hwio_ctx *ctx, const struct octool_hwio_req *req)
{
	loff_t off = 0;
	STUB.watch_mbox = ctx->mbox;
	STUB.wmb_calls = 0;
	STUB.wmb_saw_done = 0xdeadbeefUL;
	STUB.wmb_saw_result = 0xdeadbeefUL;
	ctx->mbox[OCTOOL_MBOX_DONE] = 0;
	ssize_t n = hwio_write(f, (const char *)req, sizeof(*req), &off);
	assert(n == (ssize_t)sizeof(*req));
	/* Every single dispatched request must publish result BEFORE smp_wmb() and done AFTER. */
	assert(STUB.wmb_calls == 1);
	assert(STUB.wmb_saw_done == 0);
	assert(STUB.wmb_saw_result == ctx->mbox[OCTOOL_MBOX_RESULT]);
	STUB.watch_mbox = NULL;
	return (u64)ctx->mbox[OCTOOL_MBOX_DONE];
}

static void test_init_exit_and_kernel_profile(void)
{
	/* Normal init -> exit: ZERO ioremap hardware probe on insmod! */
	assert(hwio_init() == 0);
	assert(STUB.chrdev_active == 1 && STUB.cdev_active == 1 &&
	       STUB.class_active == 1 && STUB.device_active == 1);
	assert(STUB.ioremap_calls == 0);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	assert(STUB.class_create_arg_count == 1);
#else
	assert(STUB.class_create_arg_count == 2);
#endif
	hwio_exit();
	assert(STUB.chrdev_active == 0 && STUB.cdev_active == 0 &&
	       STUB.class_active == 0 && STUB.device_active == 0);

	/* Failure unwind at every step leaves zero leaked registrations. */
	STUB.fail_alloc_chrdev = -EBUSY;
	assert(hwio_init() == -EBUSY && STUB.chrdev_active == 0);
	STUB.fail_alloc_chrdev = 0;

	STUB.fail_cdev_add = -ENOMEM;
	assert(hwio_init() == -ENOMEM && STUB.chrdev_active == 0 && STUB.cdev_active == 0);
	STUB.fail_cdev_add = 0;

	STUB.fail_class_create = -ENOMEM;
	assert(hwio_init() == -ENOMEM && STUB.chrdev_active == 0 && STUB.cdev_active == 0 && STUB.class_active == 0);
	STUB.fail_class_create = 0;

	STUB.fail_device_create = -EINVAL;
	assert(hwio_init() == -EINVAL && STUB.chrdev_active == 0 && STUB.cdev_active == 0 &&
	       STUB.class_active == 0 && STUB.device_active == 0);
	STUB.fail_device_create = 0;
}

static void test_open_permissions_oom_and_mmap_lifecycle(void)
{
	struct inode ino = {0};
	struct file f = {0};
	struct vm_area_struct vma1, vma2, vma_fork;

	/* Permission gates */
	STUB.cap_mask = 0;
	assert(hwio_open(&ino, &f) == -EPERM && f.private_data == NULL && STUB.kzalloc_live == 0);
	STUB.cap_mask = (1U << CAP_SYS_RAWIO);
	allow_unpriv = false;
	assert(hwio_open(&ino, &f) == -EPERM && STUB.kzalloc_live == 0);
	allow_unpriv = true;
	assert(hwio_open(&ino, &f) == 0 && f.private_data != NULL && STUB.ioremap_calls == 0);
	assert(hwio_release(&ino, &f) == 0 && f.private_data == NULL && STUB.kzalloc_live == 0 && STUB.page_live == 0);
	allow_unpriv = false;

	/* OOM cleanup */
	STUB.cap_mask = (1U << CAP_SYS_RAWIO) | (1U << CAP_SYS_ADMIN);
	STUB.fail_kzalloc = 1;
	assert(hwio_open(&ino, &f) == -ENOMEM && STUB.kzalloc_live == 0 && STUB.page_live == 0);
	STUB.fail_kzalloc = 0;
	STUB.fail_get_page = 1;
	assert(hwio_open(&ino, &f) == -ENOMEM && STUB.kzalloc_live == 0 && STUB.page_live == 0);
	STUB.fail_get_page = 0;

	/* Open and verify hardened hwio_mmap validations */
	assert(hwio_open(&ino, &f) == 0);
	assert(STUB.kzalloc_live == 1 && STUB.page_live == 1);

	/* len == 0 rejected */
	memset(&vma1, 0, sizeof(vma1));
	vma1.vm_start = 0x10000; vma1.vm_end = 0x10000;
#ifdef OCTOOL_STUB_HAS_VM_FLAGS_SET
	vma1.__vm_flags = VM_SHARED;
#else
	vma1.vm_flags = VM_SHARED;
#endif
	assert(hwio_mmap(&f, &vma1) == -EINVAL && vma1.vm_ops == NULL);

	/* vm_end < vm_start rejected */
	vma1.vm_start = 0x20000; vma1.vm_end = 0x10000;
	assert(hwio_mmap(&f, &vma1) == -EINVAL);

	/* len > PAGE_SIZE rejected */
	vma1.vm_start = 0x10000; vma1.vm_end = 0x10000 + 2 * PAGE_SIZE;
	assert(hwio_mmap(&f, &vma1) == -EINVAL);

	/* non-zero vm_pgoff rejected */
	vma1.vm_start = 0x10000; vma1.vm_end = 0x10000 + PAGE_SIZE; vma1.vm_pgoff = 1;
	assert(hwio_mmap(&f, &vma1) == -EINVAL);

	/* private (non-VM_SHARED) mapping rejected */
	vma1.vm_pgoff = 0;
#ifdef OCTOOL_STUB_HAS_VM_FLAGS_SET
	vma1.__vm_flags = 0;
#else
	vma1.vm_flags = 0;
#endif
	assert(hwio_mmap(&f, &vma1) == -EINVAL);

	/* remap_pfn_range failure leaves refcount & vm_ops clean */
#ifdef OCTOOL_STUB_HAS_VM_FLAGS_SET
	vma1.__vm_flags = VM_SHARED;
#else
	vma1.vm_flags = VM_SHARED;
#endif
	STUB.fail_remap_pfn = -EAGAIN;
	assert(hwio_mmap(&f, &vma1) == -EAGAIN && vma1.vm_ops == NULL && vma1.vm_private_data == NULL);
	STUB.fail_remap_pfn = 0;

	/* Valid double-mmap (legacy GUI pattern) + fork VMA open + out-of-order release */
	assert(hwio_mmap(&f, &vma1) == 0);
	assert((vma1.vm_flags & (VM_DONTDUMP | VM_DONTEXPAND)) == (VM_DONTDUMP | VM_DONTEXPAND));
	assert(vma1.vm_ops == &hwio_vm_ops && vma1.vm_private_data == f.private_data);

	memset(&vma2, 0, sizeof(vma2));
	vma2.vm_start = 0x30000; vma2.vm_end = 0x30000 + PAGE_SIZE;
#ifdef OCTOOL_STUB_HAS_VM_FLAGS_SET
	vma2.__vm_flags = VM_SHARED;
#else
	vma2.vm_flags = VM_SHARED;
#endif
	assert(hwio_mmap(&f, &vma2) == 0);

	/* Simulate fork duplicating vma1 -> vma_fork */
	memcpy(&vma_fork, &vma1, sizeof(vma_fork));
	vma_fork.vm_ops->open(&vma_fork);

	/* Release file BEFORE VMAs close: ctx & mbox MUST stay alive (no UAF/double-free)! */
	assert(hwio_release(&ino, &f) == 0 && f.private_data == NULL);
	assert(STUB.kzalloc_live == 1 && STUB.page_live == 1);

	vma_fork.vm_ops->close(&vma_fork);
	assert(vma_fork.vm_private_data == NULL && STUB.kzalloc_live == 1 && STUB.page_live == 1);
	vma1.vm_ops->close(&vma1);
	assert(vma1.vm_private_data == NULL && STUB.kzalloc_live == 1 && STUB.page_live == 1);
	vma2.vm_ops->close(&vma2);
	assert(vma2.vm_private_data == NULL && STUB.kzalloc_live == 0 && STUB.page_live == 0);
}

static void test_ioctl_read_write_and_opcodes(void)
{
	struct inode ino = {0};
	struct file f = {0};
	struct octool_hwio_caps caps = {0};
	struct octool_hwio_req req;
	struct hwio_ctx *ctx;
	u8 read_buf[4096];
	u64 token1 = 0, token2 = 0, done;
	loff_t off = 0;

	assert(hwio_open(&ino, &f) == 0);
	ctx = (struct hwio_ctx *)f.private_data;

	/* ioctl GET_CAPS_V1 */
	assert(hwio_ioctl(&f, OCTOOL_HWIO_GET_CAPS_V1, (unsigned long)(uintptr_t)&caps) == 0);
	assert(caps.magic == OCTOOL_CAPS_MAGIC && caps.version == 1 && caps.size == 32);
	assert(caps.features == OCTOOL_CAP_ALL && caps.reserved[0] == 0 && caps.reserved[1] == 0);
	assert(hwio_ioctl(&f, _IO('O', 0x7f), 0) == -ENOTTY);
	STUB.fail_copy_to_user = 1;
	assert(hwio_ioctl(&f, OCTOOL_HWIO_GET_CAPS_V1, (unsigned long)(uintptr_t)&caps) == -EFAULT);
	STUB.fail_copy_to_user = 0;

	/* read() bounds: <8 rejected, 8 (HAL) & 4096 (legacy GUI) succeed with exact token */
	assert(hwio_read(&f, (char *)read_buf, 0, &off) == -EINVAL);
	assert(hwio_read(&f, (char *)read_buf, 7, &off) == -EINVAL);
	assert(hwio_read(&f, (char *)&token1, 8, &off) == 8 && token1 == ctx->id && token1 > 0);
	off = 123; /* Legacy read() scaled off*8 OOB; ours must stay safe and return token */
	assert(hwio_read(&f, (char *)read_buf, sizeof(read_buf), &off) == 8);
	memcpy(&token2, read_buf, 8);
	assert(token2 == token1);
	STUB.fail_copy_to_user = 1;
	assert(hwio_read(&f, (char *)&token1, 8, &off) == -EFAULT);
	STUB.fail_copy_to_user = 0;

	/* write() bounds: truncated (<96) and oversized (>96) both rejected */
	memset(&req, 0, sizeof(req));
	assert(hwio_write(&f, (const char *)&req, 0, &off) == -EINVAL);
	assert(hwio_write(&f, (const char *)&req, 95, &off) == -EINVAL);
	assert(hwio_write(&f, (const char *)&req, 97, &off) == -EINVAL);
	STUB.fail_copy_from_user = 1;
	assert(hwio_write(&f, (const char *)&req, 96, &off) == -EFAULT);
	STUB.fail_copy_from_user = 0;

	/* Legacy MMIO 0x0a..0x11: single atomic readq (no 2x readl!), page-crossing 2-page map, overflow & ioremap fail */
	memset(&req, 0, sizeof(req));
	req.cmd = OCTOOL_OP_WR_MEM64; req.user_id = token1; req.data0 = 0x1008; req.data1 = 0x1122334455667788ULL;
	done = submit_req(&f, ctx, &req);
	assert(done == 1 && STUB.writeq_calls == 1 && STUB.last_ioremap_phys == 0x1000 && STUB.last_ioremap_size == PAGE_SIZE);

	STUB.readl_calls = 0; STUB.readq_calls = 0;
	req.cmd = OCTOOL_OP_RD_MEM64; req.data0 = 0x1008;
	done = submit_req(&f, ctx, &req);
	assert(done == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0x1122334455667788ULL);
	assert(STUB.readq_calls == 1 && STUB.readl_calls == 0); /* Proves single 64-bit readq */

	/* Page-crossing 64-bit MMIO at 0x1ffc maps 2 pages (0x2000), never OOBs! */
	req.cmd = OCTOOL_OP_WR_MEM64; req.data0 = 0x1ffc; req.data1 = 0xaabbccddeeff0011ULL;
	done = submit_req(&f, ctx, &req);
	assert(done == 1 && STUB.last_ioremap_phys == 0x1000 && STUB.last_ioremap_size == 2 * PAGE_SIZE);
	req.cmd = OCTOOL_OP_RD_MEM64; req.data0 = 0x1ffc;
	done = submit_req(&f, ctx, &req);
	assert(done == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0xaabbccddeeff0011ULL &&
	       STUB.last_ioremap_size == 2 * PAGE_SIZE);

	/* 32/16/8-bit MMIO round-trips + SMP ordering verified inside submit_req */
	req.cmd = OCTOOL_OP_WR_MEM32; req.data0 = 0x1020; req.data1 = 0xdeadbeefULL;
	assert(submit_req(&f, ctx, &req) == 1);
	req.cmd = OCTOOL_OP_RD_MEM32; req.data0 = 0x1020;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0xdeadbeefULL);

	req.cmd = OCTOOL_OP_WR_MEM16; req.data0 = 0x1024; req.data1 = 0xbeefULL;
	assert(submit_req(&f, ctx, &req) == 1);
	req.cmd = OCTOOL_OP_RD_MEM16; req.data0 = 0x1024;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0xbeefULL);

	req.cmd = OCTOOL_OP_WR_MEM8; req.data0 = 0x1026; req.data1 = 0x5aULL;
	assert(submit_req(&f, ctx, &req) == 1);
	req.cmd = OCTOOL_OP_RD_MEM8; req.data0 = 0x1026;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0x5aULL);

	/* Physical address wraparound -> explicit -EINVAL, zero ioremap calls */
	{
		unsigned int before = STUB.ioremap_calls;
		req.cmd = OCTOOL_OP_RD_MEM64; req.data0 = ~(u64)0 - 3;
		done = submit_req(&f, ctx, &req);
		assert(done == (((u64)(u32)-EINVAL << 32) | 1) && ctx->mbox[OCTOOL_MBOX_RESULT] == 0);
		assert(STUB.ioremap_calls == before);
	}

	/* ioremap failure -> explicit -ENOMEM completion word, zero NULL deref */
	STUB.fail_ioremap = 1;
	req.cmd = OCTOOL_OP_RD_MEM32; req.data0 = 0x1020;
	done = submit_req(&f, ctx, &req);
	assert(done == (((u64)(u32)-ENOMEM << 32) | 1) && ctx->mbox[OCTOOL_MBOX_RESULT] == 0);
	STUB.fail_ioremap = 0;
	assert(STUB.ioremap_active == 0);

	/* MSR / CPUID / TSC on online vs offline/OOB CPU */
	memset(&req, 0, sizeof(req));
	req.cmd = OCTOOL_OP_WR_MSR; req.user_id = 3; req.data0 = 0x1a0; req.data1 = 0xfeedfacecafebeefULL;
	assert(submit_req(&f, ctx, &req) == 1);
	req.cmd = OCTOOL_OP_RD_MSR; req.user_id = 3; req.data0 = 0x1a0;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0xfeedfacecafebeefULL);
	STUB.msr_err = -EIO;
	assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EIO << 32) | 1) && ctx->mbox[OCTOOL_MBOX_RESULT] == 0);
	STUB.msr_err = 0;

	/* Offline CPU (2) and out-of-range CPU (99) rejected before calling MSR/SMP helpers */
	req.user_id = 2;
	assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));
	req.user_id = 99;
	assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));

	/* Pre-narrowing 64-bit bounds check on MSR index (> 0xffffffff) */
	req.user_id = 3;
	req.cmd = OCTOOL_OP_RD_MSR; req.data0 = 0x1000001a0ULL;
	assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1) && ctx->mbox[OCTOOL_MBOX_RESULT] == 0);
	req.cmd = OCTOOL_OP_WR_MSR; req.data0 = 0x1000001a0ULL; req.data1 = 0x42;
	assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));

	/* CPUID passes explicit leaf AND subleaf (fixes legacy uninitialized ECX bug) */
	memset(&req, 0, sizeof(req));
	req.cmd = OCTOOL_OP_CPUID; req.user_id = 1; req.data0 = 0x07; req.data1 = 0x02;
	assert(submit_req(&f, ctx, &req) == 1);
	assert(STUB.cpuid_last_leaf == 0x07 && STUB.cpuid_last_sub == 0x02);
	assert(ctx->mbox[OCTOOL_MBOX_RESULT]  == (0x07U ^ 0x11110000U));
	assert(ctx->mbox[OCTOOL_MBOX_RESULT2] == (0x02U ^ 0x22220000U));
	assert(ctx->mbox[OCTOOL_MBOX_RESULT3] == 0x33330002U);
	assert(ctx->mbox[OCTOOL_MBOX_RESULT4] == 0x44440007U);
	/* Pre-narrowing 64-bit bounds check on CPUID leaf/subleaf (> 0xffffffff) */
	req.data0 = 0x100000007ULL; req.data1 = 0;
	assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));
	assert(ctx->mbox[OCTOOL_MBOX_RESULT] == 0 && ctx->mbox[OCTOOL_MBOX_RESULT2] == 0 &&
	       ctx->mbox[OCTOOL_MBOX_RESULT3] == 0 && ctx->mbox[OCTOOL_MBOX_RESULT4] == 0);
	req.data0 = 0x07; req.data1 = 0x100000002ULL;
	assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));
	assert(ctx->mbox[OCTOOL_MBOX_RESULT] == 0 && ctx->mbox[OCTOOL_MBOX_RESULT2] == 0 &&
	       ctx->mbox[OCTOOL_MBOX_RESULT3] == 0 && ctx->mbox[OCTOOL_MBOX_RESULT4] == 0);
	req.data0 = 0x07; req.data1 = 0x02;
	req.user_id = 2; /* offline CPU clears all 4 slots */
	assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));
	assert(ctx->mbox[OCTOOL_MBOX_RESULT] == 0 && ctx->mbox[OCTOOL_MBOX_RESULT2] == 0 &&
	       ctx->mbox[OCTOOL_MBOX_RESULT3] == 0 && ctx->mbox[OCTOOL_MBOX_RESULT4] == 0);

	/* TSC & CPU cores */
	memset(&req, 0, sizeof(req));
	req.cmd = OCTOOL_OP_RD_TSC; req.user_id = 0;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == STUB.tsc_value);
	req.cmd = OCTOOL_OP_CPU_CORES;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 3);

	/* Port I/O 8/16/32 + pre-narrowing / wraparound rejection */
	memset(&req, 0, sizeof(req));
	req.cmd = OCTOOL_OP_OUT_8; req.data0 = 0x80; req.data1 = 0xa5U;
	assert(submit_req(&f, ctx, &req) == 1);
	req.cmd = OCTOOL_OP_IN_8; req.data0 = 0x80;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0xa5U);
	req.cmd = OCTOOL_OP_OUT_16; req.data0 = 0x82; req.data1 = 0x5aa5U;
	assert(submit_req(&f, ctx, &req) == 1);
	req.cmd = OCTOOL_OP_IN_16; req.data0 = 0x82;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0x5aa5U);
	req.cmd = OCTOOL_OP_OUT_32; req.data0 = 0xcf8; req.data1 = 0x80001234U;
	assert(submit_req(&f, ctx, &req) == 1);
	req.cmd = OCTOOL_OP_IN_32; req.data0 = 0xcf8;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0x80001234U);
	/* Max valid boundary ports: 0xffff (8-bit), 0xfffe (16-bit), 0xfffc (32-bit) */
	req.cmd = OCTOOL_OP_OUT_8;  req.data0 = 0xffffULL; req.data1 = 0x11; assert(submit_req(&f, ctx, &req) == 1);
	req.cmd = OCTOOL_OP_IN_8;   req.data0 = 0xffffULL; assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0x11);
	req.cmd = OCTOOL_OP_OUT_16; req.data0 = 0xfffeULL; req.data1 = 0x2233; assert(submit_req(&f, ctx, &req) == 1);
	req.cmd = OCTOOL_OP_IN_16;  req.data0 = 0xfffeULL; assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0x2233);
	req.cmd = OCTOOL_OP_OUT_32; req.data0 = 0xfffcULL; req.data1 = 0x44556677; assert(submit_req(&f, ctx, &req) == 1);
	req.cmd = OCTOOL_OP_IN_32;  req.data0 = 0xfffcULL; assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0x44556677);
	/* Reject port aliasing (>0xffff) and 16-bit I/O space wraparound */
	req.cmd = OCTOOL_OP_IN_8;   req.data0 = 0x10080ULL; assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));
	req.cmd = OCTOOL_OP_OUT_8;  req.data0 = 0x10000ULL; req.data1 = 0xff; assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));
	req.cmd = OCTOOL_OP_IN_16;  req.data0 = 0xffffULL;  assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));
	req.cmd = OCTOOL_OP_OUT_16; req.data0 = 0xffffULL;  req.data1 = 1; assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));
	req.cmd = OCTOOL_OP_IN_32;  req.data0 = 0xfffdULL;  assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));
	req.cmd = OCTOOL_OP_OUT_32; req.data0 = 0xffffULL;  req.data1 = 1; assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));
	assert(STUB.io_ports[0x80] == 0xa5U); /* Must not have been clobbered by 0x10080 */

	/* PCIe extended config (0x100..0xffc) + conventional cfg_size guard */
	memset(&req, 0, sizeof(req));
	req.cmd = OCTOOL_OP_PCI_WR; req.data0 = 0x80; req.data1 = 0x15; req.data2 = 2;
	req.data3 = 0x200; req.data4 = 4; req.data5 = 0x55667788U;
	assert(submit_req(&f, ctx, &req) == 1 && STUB.pci_last_off == 0x200 && STUB.pci_last_width == 4);
	req.cmd = OCTOOL_OP_PCI_RD;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0x55667788U);
	STUB.pci_cfg_size = 256;
	assert(submit_req(&f, ctx, &req) == (((u64)(u32)-EINVAL << 32) | 1));
	STUB.pci_cfg_size = 4096;

	/* Plain EC + Atomic Banked EC RAM (0xFF bank select + target reg under mutex) */
	memset(&req, 0, sizeof(req));
	req.cmd = OCTOOL_OP_EC_WR; req.data0 = 0x20; req.data1 = 0x6b;
	assert(submit_req(&f, ctx, &req) == 1);
	req.cmd = OCTOOL_OP_EC_RD; req.data0 = 0x20;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0x6b);
	req.cmd = OCTOOL_OP_EC_BANK_WR; req.data0 = 0x0b; req.data1 = 2; req.data2 = 0x7c;
	assert(submit_req(&f, ctx, &req) == 1 && STUB.ec_bank == 2 && STUB.ec_banks[2][0x0b] == 0x7c);
	req.cmd = OCTOOL_OP_EC_BANK_WR; req.data0 = 0x0b; req.data1 = 4; req.data2 = 0x31;
	assert(submit_req(&f, ctx, &req) == 1 && STUB.ec_bank == 4 && STUB.ec_banks[4][0x0b] == 0x31);
	req.cmd = OCTOOL_OP_EC_BANK_RD; req.data0 = 0x0b; req.data1 = 2;
	assert(submit_req(&f, ctx, &req) == 1 && ctx->mbox[OCTOOL_MBOX_RESULT] == 0x7c);
	/* EC -ETIME normalizes to explicit -ETIMEDOUT */
	STUB.ec_err_pos = 0; STUB.ec_err_seq[0] = -ETIME;
	assert(submit_req(&f, ctx, &req) == (((u64)(u32)-ETIMEDOUT << 32) | 1) && ctx->mbox[OCTOOL_MBOX_RESULT] == 0);
	STUB.ec_err_pos = 0; memset(STUB.ec_err_seq, 0, sizeof(STUB.ec_err_seq));

	/* Explicitly unexposed legacy opcode 0x19 (amd_read_special_address32) -> -EOPNOTSUPP */
	memset(&req, 0, sizeof(req));
	req.cmd = 0x19ULL; req.data0 = 0x12345678ULL;
	done = submit_req(&f, ctx, &req);
	assert(done == (((u64)(u32)-EOPNOTSUPP << 32) | 1) && ctx->mbox[OCTOOL_MBOX_RESULT] == 0);

	/* Unknown & legacy-isolated opcodes (0x00..0x09, 0x12..0x18, >=0x1a) -> explicit -EINVAL */
	{
		const u64 unknown_ops[] = {
			0x00, 0x01, 0x02, 0x03, 0x08, 0x09, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
			0x1a, 0x1b, 0x1f, 0x24, 0x42, 0x54, 0x61, 0xff, 0xffffffffULL, ~(u64)0
		};
		for (size_t i = 0; i < sizeof(unknown_ops)/sizeof(unknown_ops[0]); ++i) {
			memset(&req, 0, sizeof(req));
			req.cmd = unknown_ops[i];
			done = submit_req(&f, ctx, &req);
			assert(done == (((u64)(u32)-EINVAL << 32) | 1) && ctx->mbox[OCTOOL_MBOX_RESULT] == 0);
		}
	}

	assert(hwio_release(&ino, &f) == 0 && f.private_data == NULL);
}

static void test_mmio_phys_addr_bounds(void)
{
	struct inode ino = {0};
	struct file f = {0};
	struct octool_hwio_req req;
	struct hwio_ctx *ctx;
	u64 done;
	u64 last_page_48 = (1ULL << 48) - PAGE_SIZE;

	assert(hwio_open(&ino, &f) == 0);
	ctx = (struct hwio_ctx *)f.private_data;
	assert(STUB.boot_cpu.x86_phys_bits == 48);
	assert(STUB.ioremap_calls == 0);

	/*
	 * Live Rocky 8.10 / AMD AM5 regression address (bit 55 set > 48-bit
	 * physical address space): must return -ERANGE BEFORE ioremap().
	 */
	memset(&req, 0, sizeof(req));
	req.user_id = ctx->id;
	req.cmd = OCTOOL_OP_RD_MEM32;
	req.data0 = 0x0080000000013000ULL;
	done = submit_req(&f, ctx, &req);
	assert(done == (((u64)(u32)-ERANGE << 32) | 1));
	assert(ctx->mbox[OCTOOL_MBOX_RESULT] == 0);
	assert(STUB.ioremap_calls == 0);

	req.cmd = OCTOOL_OP_WR_MEM32;
	req.data0 = 0x0080000000013000ULL;
	req.data1 = 0x12345678ULL;
	done = submit_req(&f, ctx, &req);
	assert(done == (((u64)(u32)-ERANGE << 32) | 1));
	assert(STUB.ioremap_calls == 0);

	/* Exact out-of-range boundary (1ULL << 48) rejected before ioremap(). */
	req.cmd = OCTOOL_OP_RD_MEM32;
	req.data0 = 1ULL << 48;
	done = submit_req(&f, ctx, &req);
	assert(done == (((u64)(u32)-ERANGE << 32) | 1));
	assert(ctx->mbox[OCTOOL_MBOX_RESULT] == 0);
	assert(STUB.ioremap_calls == 0);

	req.cmd = OCTOOL_OP_WR_MEM32;
	req.data0 = 1ULL << 48;
	req.data1 = 0xabcdef01ULL;
	done = submit_req(&f, ctx, &req);
	assert(done == (((u64)(u32)-ERANGE << 32) | 1));
	assert(STUB.ioremap_calls == 0);

	/* Page-crossing access spilling past 48-bit limit rejected before ioremap(). */
	req.cmd = OCTOOL_OP_RD_MEM64;
	req.data0 = (1ULL << 48) - 4ULL;
	done = submit_req(&f, ctx, &req);
	assert(done == (((u64)(u32)-ERANGE << 32) | 1));
	assert(ctx->mbox[OCTOOL_MBOX_RESULT] == 0);
	assert(STUB.ioremap_calls == 0);

	req.cmd = OCTOOL_OP_WR_MEM64;
	req.data0 = (1ULL << 48) - 4ULL;
	req.data1 = 0x55aa55aa55aa55aaULL;
	done = submit_req(&f, ctx, &req);
	assert(done == (((u64)(u32)-ERANGE << 32) | 1));
	assert(STUB.ioremap_calls == 0);

	/* Highest valid page ((1ULL << 48) - PAGE_SIZE) is allowed. */
	req.cmd = OCTOOL_OP_WR_MEM64;
	req.data0 = last_page_48;
	req.data1 = 0x0102030405060708ULL;
	done = submit_req(&f, ctx, &req);
	assert(done == 1 && STUB.ioremap_calls == 1);
	assert(STUB.last_ioremap_phys == last_page_48 && STUB.last_ioremap_size == PAGE_SIZE);

	req.cmd = OCTOOL_OP_RD_MEM64;
	req.data0 = last_page_48;
	done = submit_req(&f, ctx, &req);
	assert(done == 1 && STUB.ioremap_calls == 2);
	assert(ctx->mbox[OCTOOL_MBOX_RESULT] == 0x0102030405060708ULL);

	/* Highest valid aligned qword ((1ULL << 48) - 8) fits in last page. */
	req.cmd = OCTOOL_OP_RD_MEM64;
	req.data0 = (1ULL << 48) - 8ULL;
	done = submit_req(&f, ctx, &req);
	assert(done == 1 && STUB.ioremap_calls == 3);
	assert(STUB.last_ioremap_phys == last_page_48 && STUB.last_ioremap_size == PAGE_SIZE);

	/* Respect wider CPU physical address width (e.g. 52-bit LA57/EPYC). */
	STUB.boot_cpu.x86_phys_bits = 52;
	req.cmd = OCTOOL_OP_RD_MEM32;
	req.data0 = 1ULL << 48;
	done = submit_req(&f, ctx, &req);
	assert(done == 1 && STUB.ioremap_calls == 4);

	req.data0 = 1ULL << 52;
	done = submit_req(&f, ctx, &req);
	assert(done == (((u64)(u32)-ERANGE << 32) | 1) && STUB.ioremap_calls == 4);

	req.data0 = 0x0080000000013000ULL;
	done = submit_req(&f, ctx, &req);
	assert(done == (((u64)(u32)-ERANGE << 32) | 1) && STUB.ioremap_calls == 4);

	assert(hwio_release(&ino, &f) == 0 && f.private_data == NULL);
}

int main(void)
{
	reset_stub();
	test_init_exit_and_kernel_profile();
	reset_stub();
	test_open_permissions_oom_and_mmap_lifecycle();
	reset_stub();
	test_ioctl_read_write_and_opcodes();
	reset_stub();
	test_mmio_phys_addr_bounds();
	reset_stub();

#ifdef OCTOOL_STUB_HAS_VM_FLAGS_SET
	const char *vm_flags_mode = "const+vm_flags_set";
#else
	const char *vm_flags_mode = "direct-assign";
#endif
	printf("PASS: production octool_hwio.c verified under Linux %d.%d.%d stub profile "
	       "(class_create=%u-arg, vm_flags=%s, file.private_data=+0x%zx)\n",
	       OCTOOL_STUB_KVER_MAJOR, OCTOOL_STUB_KVER_MINOR, OCTOOL_STUB_KVER_PATCH,
	       (unsigned)(LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0) ? 1 : 2),
	       vm_flags_mode,
	       offsetof(struct file, private_data));
	return 0;
}

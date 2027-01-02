// SPDX-License-Identifier: GPL-2.0
/*
 * octool_hwio - low-level hardware access backend for octool.
 *
 * This is a clean-room reimplementation of the peter_kernel character driver
 * that octool talks to, written for portability across EL7-EL10 and
 * Ubuntu 20.04-26.04 and Debian 11-13. The successful MMIO request layout,
 * opcodes and mailbox offsets match the shipped binary. This does NOT prove
 * drop-in operation: its loader handshake is separate, and its full 64-bit
 * done==1 wait cannot consume this module's negative errno completion words.
 * See docs/legacy-mailbox-contract.md and docs/legacy-module-handoff.md.
 *
 * On top of that it exposes MSR, port-I/O, PCI-config and EC operations
 * through the same device for the reconstructed GUI/HAL. Signing, trust,
 * permissions and hardware behavior need target-machine acceptance; the
 * old binary's direct paths are not redirected by loading this module.
 * Those opcodes use this module's own numbering
 * (see below) - the shipped binary never sends them, so there is nothing to be
 * compatible with; octool's access layer is updated to match.
 *
 * Design notes vs. the original:
 *  - No per-CPU kthread. The original created a kthread per request with
 *    kthread_create_on_cpu(), which is not exported before Linux 5.17 and made
 *    the module fail to build on old kernels. CPU-pinned operations (MSR,
 *    CPUID, TSC) use the in-tree rdmsr_safe_on_cpu()/smp_call_function_single()
 *    helpers, which exist on the target kernels. MMIO/PCI/port ops are CPU
 *    agnostic and run inline. Kbuild probes class_create() and TSC accessors
 *    against the configured distribution headers, including EL7 backports.
 *  - Every operation is gated on CAP_SYS_RAWIO, checked at open().
 *  - Reads/writes of the request are bounds-checked; ioremap mappings are
 *    released on every path.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/version.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/io.h>
#include <linux/capability.h>
#include <linux/pci.h>
#include <linux/acpi.h>
#include <linux/smp.h>
#include <linux/cpumask.h>
#include <linux/atomic.h>
#include <linux/kref.h>
#include <linux/mutex.h>
#include <asm/msr.h>
#include <asm/cpufeature.h>
#include <asm/tsc.h>
#include <asm/processor.h>
#include <asm/io.h>
#include "octool_hwio_abi.h"
#include "../abi/octool_hwio_caps.h"
#include "octool_bus_access.h"

#define DRV_NAME	"octool_hwio"
#define DEFAULT_DEVNAME	"mydev"		/* octool opens /dev/mydev */

/* Legacy opcode 0x19 (amd_read_special_address32: raw rdmsr 0xC0011012 with
 * RBX=addr, RSI=0) is unused in the shipped GUI and intentionally unexposed
 * due to ring-0 #GP/write hazard on non-AMD or unsupported families. */
#define OCTOOL_LEGACY_UNEXPOSED_AMD_SPECIAL 0x19ULL

#ifndef WRITE_ONCE
#define WRITE_ONCE(x, val) do { (*(volatile typeof(x) *)&(x) = (val)); } while (0)
#endif

#ifndef READ_ONCE
#define READ_ONCE(x) (*(const volatile typeof(x) *)&(x))
#endif

/*
 * Multi-kernel source compatibility adapters covering Linux 6.2, 6.8, 6.17
 * (plus EL7-EL10 / Debian / Ubuntu backports):
 *  - class_create(): 2-arg (THIS_MODULE, name) on <=6.3 (incl. 6.2),
 *    1-arg (name) on >=6.4 (incl. 6.8, 6.17) and vendor backports probed via
 *    Kbuild's PK_CLASS_CREATE_1ARG.
 *  - vm_flags_set(): vma->vm_flags became const in Linux 6.3 (and RHEL 9.5,
 *    5.14.0-503.11.1.el9_5; RHEL 9.4 5.14.0-427 does NOT declare vm_flags_set),
 *    requiring vm_flags_set() on 6.8/6.17/RHEL 9.5+ while 6.2/RHEL <=9.4 use
 *    vma->vm_flags |=.
 *  - Struct layouts (file->private_data 0xc8->0x18 in 6.17, vm_area_struct
 *    member shifts, cpuinfo_x86 cpu_core_id->topo.core_id in 6.7+, and 6.17
 *    _noprof allocation macros) are handled strictly through kernel headers,
 *    never hardcoded offsets or raw page-refcount vm_fault paths.
 */
static inline struct class *octool_class_create(const char *name)
{
#if defined(PK_CLASS_CREATE_1ARG)
	return class_create(name);
#elif defined(PK_CLASS_CREATE_2ARG)
	return class_create(THIS_MODULE, name);
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	return class_create(name);
#else
	return class_create(THIS_MODULE, name);
#endif
}

#if defined(RHEL_RELEASE_CODE) && defined(RHEL_RELEASE_VERSION)
#if RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(9, 5)
#define OCTOOL_USE_VM_FLAGS_SET 1
#endif
#endif
#if defined(PK_HAS_VM_FLAGS_SET) || LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
#ifndef OCTOOL_USE_VM_FLAGS_SET
#define OCTOOL_USE_VM_FLAGS_SET 1
#endif
#endif

static inline void octool_vm_flags_set(struct vm_area_struct *vma,
				       vm_flags_t flags)
{
#ifdef OCTOOL_USE_VM_FLAGS_SET
	vm_flags_set(vma, flags);
#else
	vma->vm_flags |= flags;
#endif
}

static char *devname = DEFAULT_DEVNAME;
module_param(devname, charp, 0444);
MODULE_PARM_DESC(devname, "character device name under /dev (default: mydev)");

/* Allow non-root openers that hold CAP_SYS_RAWIO only; off by default keeps
 * the node effectively root-only even if its mode is loosened. */
static bool allow_unpriv;
module_param(allow_unpriv, bool, 0644);
MODULE_PARM_DESC(allow_unpriv, "permit any opener holding CAP_SYS_RAWIO (default: N)");

/*
 * Mailbox: one page shared with userspace via mmap(offset 0). octool clears
 * slot[0] to 0, issues the write(), then spins until slot[0] == 1 and reads
 * the scalar result from slot[1] (byte offset 8). CPUID returns four dwords in
 * slot[1..4]. Do not change slot[0]/slot[1] - the shipped binary depends on
 * them.
 *
 * Lifetime: ctx is refcounted via kref across the open file handle AND every
 * mapped VMA (including fork-duplicated VMAs), preventing any dangling pointer,
 * UAF, or double-free on release/unmap/exit.
 */
struct hwio_ctx {
	struct kref	ref;
	struct mutex	lock;		/* serializes requests on this open */
	unsigned long	*mbox;		/* one zeroed page */
	u64		id;
};


static dev_t hwio_devt;
static struct cdev hwio_cdev;
static struct class *hwio_class;
static atomic64_t id_ctr = ATOMIC64_INIT(1);

static void hwio_ctx_release(struct kref *kref)
{
	struct hwio_ctx *ctx = container_of(kref, struct hwio_ctx, ref);

	if (ctx->mbox) {
		free_page((unsigned long)ctx->mbox);
		ctx->mbox = NULL;
	}
	kfree(ctx);
}

/* ---- MMIO --------------------------------------------------------------- */
/*
 * Compute a page-aligned mapping covering [phys, phys + width - 1] without
 * wrapping 64-bit physical address space and without OOB page faults when an
 * access crosses a 4 KiB page boundary (fixing the single-page ioremap OOB
 * regression observed in legacy 6.8/6.17 peter_kernel*.ko). 64-bit reads
 * execute a single readq() (never split into two readl() calls).
 */
static int mmio_map_bounds(u64 phys, int width, u64 *page_base,
			   size_t *page_off, size_t *map_len)
{
	u64 base;
	size_t off;
	size_t len;

	if (width != 1 && width != 2 && width != 4 && width != 8)
		return -EINVAL;
	if (phys > (~(u64)0) - (u64)(width - 1))
		return -EINVAL;
	base = phys & ~((u64)PAGE_SIZE - 1);
	off = (size_t)(phys & ((u64)PAGE_SIZE - 1));
	len = (off + (size_t)width > PAGE_SIZE) ? (2UL * PAGE_SIZE) : PAGE_SIZE;
	if (base > (~(u64)0) - (u64)(len - 1) || off + (size_t)width > len)
		return -EINVAL;
#ifdef CONFIG_X86
	/*
	 * Reject physical addresses exceeding the CPU's physical address width
	 * before calling ioremap()/memremap(), avoiding x86 __ioremap_caller()
	 * WARN_ON stack traces on out-of-range physical addresses.
	 */
	if (boot_cpu_data.x86_phys_bits >= 32 &&
	    boot_cpu_data.x86_phys_bits < 64) {
		u64 limit = 1ULL << boot_cpu_data.x86_phys_bits;

		if (base + (u64)(len - 1) >= limit)
			return -ERANGE;
	}
#endif
	*page_base = base;
	*page_off = off;
	*map_len = len;
	return 0;
}

static int mmio_read(u64 phys, int width, u64 *out)
{
	void __iomem *base;
	void __iomem *addr;
	u64 page_base = 0;
	size_t page_off = 0, map_len = 0;
	int rc;

	rc = mmio_map_bounds(phys, width, &page_base, &page_off, &map_len);
	if (rc)
		return rc;
	base = ioremap(page_base, map_len);
	if (!base) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 3, 0) && \
	(!defined(OCTOOL_KMOD_STUB_ENV_H) || defined(OCTOOL_STUB_HAS_MEMREMAP))
		/*
		 * Firmware-reserved DRAM regions (e.g. AMD SMU PM tables in
		 * /proc/iomem "Reserved") are often tracked as write-back (WB)
		 * in x86 PAT, causing UC- ioremap() to return NULL. Fall back
		 * to read-only WB memremap() here; mmio_write() remains
		 * ioremap()-only and never writes to WB RAM via memremap().
		 */
		void *ram_base = memremap(page_base, map_len, MEMREMAP_WB);

		if (ram_base) {
			u8 *ram_addr = (u8 *)ram_base + page_off;

			if (((unsigned long)ram_addr & ((unsigned long)width - 1UL)) == 0) {
				switch (width) {
				case 1: *out = READ_ONCE(*(u8 *)ram_addr); break;
				case 2: *out = READ_ONCE(*(u16 *)(void *)ram_addr); break;
				case 4: *out = READ_ONCE(*(u32 *)(void *)ram_addr); break;
				case 8: *out = READ_ONCE(*(u64 *)(void *)ram_addr); break;
				default: memunmap(ram_base); return -EINVAL;
				}
			} else {
				switch (width) {
				case 2: {
					u16 v = 0;

					memcpy(&v, ram_addr, sizeof(v));
					*out = v;
					break;
				}
				case 4: {
					u32 v = 0;

					memcpy(&v, ram_addr, sizeof(v));
					*out = v;
					break;
				}
				case 8: {
					u64 v = 0;

					memcpy(&v, ram_addr, sizeof(v));
					*out = v;
					break;
				}
				default:
					memunmap(ram_base);
					return -EINVAL;
				}
			}
			memunmap(ram_base);
			return 0;
		}
#endif
		return -ENOMEM;
	}
	addr = (u8 __iomem *)base + page_off;
	switch (width) {
	case 1: *out = readb(addr); break;
	case 2: *out = readw(addr); break;
	case 4: *out = readl(addr); break;
	case 8: *out = readq(addr); break;
	default: iounmap(base); return -EINVAL;
	}
	iounmap(base);
	return 0;
}

static int mmio_write(u64 phys, int width, u64 val)
{
	void __iomem *base;
	void __iomem *addr;
	u64 page_base = 0;
	size_t page_off = 0, map_len = 0;
	int rc;

	rc = mmio_map_bounds(phys, width, &page_base, &page_off, &map_len);
	if (rc)
		return rc;
	base = ioremap(page_base, map_len);
	if (!base)
		return -ENOMEM;
	addr = (u8 __iomem *)base + page_off;
	switch (width) {
	case 1: writeb((u8)val, addr); break;
	case 2: writew((u16)val, addr); break;
	case 4: writel((u32)val, addr); break;
	case 8: writeq(val, addr); break;
	default: iounmap(base); return -EINVAL;
	}
	iounmap(base);
	return 0;
}

/* ---- CPUID / TSC on a target CPU ---------------------------------------- */
struct cpuid_arg { u32 leaf, sub, a, b, c, d; };
static void do_cpuid(void *p)
{
	struct cpuid_arg *x = p;

	cpuid_count(x->leaf, x->sub, &x->a, &x->b, &x->c, &x->d);
}

struct tsc_arg { u64 v; };
static void do_rdtsc(void *p)
{
#ifdef PK_TSC_USE_RDTSCLL
	u64 value;
	rdtscll(value);
	((struct tsc_arg *)p)->v = value;
#else
	((struct tsc_arg *)p)->v = rdtsc();
#endif
}

/* ---- request dispatch --------------------------------------------------- */
static void dispatch(struct hwio_ctx *ctx, struct octool_hwio_req *r)
{
	unsigned long *mbox = ctx->mbox;
	unsigned int cpu = (unsigned int)r->user_id;
	u64 res = 0;
	int rc = 0;

	/* Reject an invalid CPU for CPU-specific requests. Falling back to the
	 * caller's CPU could write an MSR on a different processor. MMIO keeps
	 * accepting the legacy per-open token in this field, as before. */
	if ((r->cmd == OCTOOL_OP_RD_MSR || r->cmd == OCTOOL_OP_WR_MSR ||
	     r->cmd == OCTOOL_OP_CPUID || r->cmd == OCTOOL_OP_RD_TSC) &&
	    (r->user_id >= nr_cpu_ids || !cpu_online(cpu))) {
		rc = -EINVAL;
		mbox[OCTOOL_MBOX_RESULT]  = 0;
		mbox[OCTOOL_MBOX_RESULT2] = 0;
		mbox[OCTOOL_MBOX_RESULT3] = 0;
		mbox[OCTOOL_MBOX_RESULT4] = 0;
		goto done;
	}

	switch (r->cmd) {
	/* MMIO success layout is preserved; see the error-completion caveat below. */
	case OCTOOL_OP_RD_MEM8:  rc = mmio_read(r->data0, 1, &res); break;
	case OCTOOL_OP_RD_MEM16: rc = mmio_read(r->data0, 2, &res); break;
	case OCTOOL_OP_RD_MEM32: rc = mmio_read(r->data0, 4, &res); break;
	case OCTOOL_OP_RD_MEM64: rc = mmio_read(r->data0, 8, &res); break;
	case OCTOOL_OP_WR_MEM8:  rc = mmio_write(r->data0, 1, r->data1); break;
	case OCTOOL_OP_WR_MEM16: rc = mmio_write(r->data0, 2, r->data1); break;
	case OCTOOL_OP_WR_MEM32: rc = mmio_write(r->data0, 4, r->data1); break;
	case OCTOOL_OP_WR_MEM64: rc = mmio_write(r->data0, 8, r->data1); break;

	/* MSR / CPUID / TSC on a target CPU */
	case OCTOOL_OP_RD_MSR: {
		u32 lo, hi;

		if (r->data0 > 0xffffffffULL) {
			rc = -EINVAL;
			break;
		}
		rc = rdmsr_safe_on_cpu(cpu, (u32)r->data0, &lo, &hi);
		res = rc ? 0 : ((u64)hi << 32) | lo;
		break;
	}
	case OCTOOL_OP_WR_MSR:
		if (r->data0 > 0xffffffffULL) {
			rc = -EINVAL;
			break;
		}
		rc = wrmsr_safe_on_cpu(cpu, (u32)r->data0,
				       (u32)r->data1, (u32)(r->data1 >> 32));
		break;
	case OCTOOL_OP_RD_TSC: {
		struct tsc_arg a = { 0 };

		rc = smp_call_function_single(cpu, do_rdtsc, &a, 1);
		res = rc ? 0 : a.v;
		break;
	}
	case OCTOOL_OP_CPUID: {
		struct cpuid_arg a;

		if (r->data0 > 0xffffffffULL || r->data1 > 0xffffffffULL) {
			rc = -EINVAL;
			mbox[OCTOOL_MBOX_RESULT]  = 0;
			mbox[OCTOOL_MBOX_RESULT2] = 0;
			mbox[OCTOOL_MBOX_RESULT3] = 0;
			mbox[OCTOOL_MBOX_RESULT4] = 0;
			goto done;
		}
		memset(&a, 0, sizeof(a));
		a.leaf = (u32)r->data0;
		a.sub = (u32)r->data1;
		rc = smp_call_function_single(cpu, do_cpuid, &a, 1);
		mbox[OCTOOL_MBOX_RESULT]  = rc ? 0 : a.a;
		mbox[OCTOOL_MBOX_RESULT2] = rc ? 0 : a.b;
		mbox[OCTOOL_MBOX_RESULT3] = rc ? 0 : a.c;
		mbox[OCTOOL_MBOX_RESULT4] = rc ? 0 : a.d;
		res = rc ? 0 : a.a;
		goto done;	/* multi-word result already stored */
	}

	/* Port I/O: validate 16-bit x86 I/O port range before narrowing so high
	 * bits never alias lower ports and 16/32-bit accesses cannot wrap 0xFFFF. */
	case OCTOOL_OP_IN_8:
		if (r->data0 > 0x10000ULL - 1) { rc = -EINVAL; break; }
		res = inb((u16)r->data0);
		break;
	case OCTOOL_OP_IN_16:
		if (r->data0 > 0x10000ULL - 2) { rc = -EINVAL; break; }
		res = inw((u16)r->data0);
		break;
	case OCTOOL_OP_IN_32:
		if (r->data0 > 0x10000ULL - 4) { rc = -EINVAL; break; }
		res = inl((u16)r->data0);
		break;
	case OCTOOL_OP_OUT_8:
		if (r->data0 > 0x10000ULL - 1) { rc = -EINVAL; break; }
		outb((u8)r->data1, (u16)r->data0);
		break;
	case OCTOOL_OP_OUT_16:
		if (r->data0 > 0x10000ULL - 2) { rc = -EINVAL; break; }
		outw((u16)r->data1, (u16)r->data0);
		break;
	case OCTOOL_OP_OUT_32:
		if (r->data0 > 0x10000ULL - 4) { rc = -EINVAL; break; }
		outl((u32)r->data1, (u16)r->data0);
		break;

	/* PCI config through the core; domain 0, conventional + PCIe extended
	 * space validated against pdev->cfg_size (up to 4096 bytes). */
	case OCTOOL_OP_PCI_RD:
	case OCTOOL_OP_PCI_WR:
		rc = octool_pci_access(r->data0, r->data1, r->data2, r->data3,
				       r->data4, r->data5, r->cmd == OCTOOL_OP_PCI_WR, &res);
		break;

	/* First EC registered by the ACPI subsystem; never raw fixed ports. */
	case OCTOOL_OP_EC_RD:
	case OCTOOL_OP_EC_WR:
		rc = octool_ec_access(r->data0, r->data1,
				      r->cmd == OCTOOL_OP_EC_WR, &res);
		break;

	/* Atomic banked EC RAM: reg 0xFF bank select + reg access under mutex. */
	case OCTOOL_OP_EC_BANK_RD:
	case OCTOOL_OP_EC_BANK_WR:
		rc = octool_ec_bank_access(r->data0, r->data1, r->data2,
					   r->cmd == OCTOOL_OP_EC_BANK_WR, &res);
		break;

	case OCTOOL_OP_CPU_CORES:
		res = num_online_cpus();
		break;

	/* Explicitly refuse legacy opcode 0x19 (amd_read_special_address32):
	 * unused in shipped GUI and intentionally unexposed unless separately
	 * authorized and exception-table protected. */
	case OCTOOL_LEGACY_UNEXPOSED_AMD_SPECIAL:
		rc = -EOPNOTSUPP;
		res = 0;
		break;

	/* All other unknown/legacy-isolated opcodes (including >= 0x1a outside
	 * the defined extension table) complete with explicit -EINVAL rather
	 * than hanging silently or faking success. */
	default:
		rc = -EINVAL;
		res = 0;
		break;
	}

	mbox[OCTOOL_MBOX_RESULT] = rc ? 0 : res;
done:
	/* Publish result words BEFORE the completion word with a write memory
	 * barrier (fixing legacy 6.8/6.17 mem_read32's pt[0]-before-pt[1] race).
	 * Success is exactly 1. The HAL understands negative errno in the high
	 * half; the original GUI waits for the entire word to equal 1 and will
	 * hang on errors. Do not erase errno to manufacture a successful reading. */
	smp_wmb();
	WRITE_ONCE(mbox[OCTOOL_MBOX_DONE], rc ? (u64)(u32)rc << 32 | 1 : 1);
}

/* ---- VMA ops ------------------------------------------------------------ */
static void hwio_vma_open(struct vm_area_struct *vma)
{
	struct hwio_ctx *ctx = vma->vm_private_data;

	if (ctx)
		kref_get(&ctx->ref);
}

static void hwio_vma_close(struct vm_area_struct *vma)
{
	struct hwio_ctx *ctx = vma->vm_private_data;

	vma->vm_private_data = NULL;
	if (ctx)
		kref_put(&ctx->ref, hwio_ctx_release);
}

static const struct vm_operations_struct hwio_vm_ops = {
	.open  = hwio_vma_open,
	.close = hwio_vma_close,
};

/* ---- file ops ----------------------------------------------------------- */
static int hwio_open(struct inode *ino, struct file *f)
{
	struct hwio_ctx *ctx;

	(void)ino;
	if (!capable(CAP_SYS_RAWIO))
		return -EPERM;
	if (!allow_unpriv && !capable(CAP_SYS_ADMIN))
		return -EPERM;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->mbox = (unsigned long *)get_zeroed_page(GFP_KERNEL);
	if (!ctx->mbox) {
		kfree(ctx);
		return -ENOMEM;
	}
	kref_init(&ctx->ref);
	mutex_init(&ctx->lock);
	ctx->id = atomic64_inc_return(&id_ctr);
	f->private_data = ctx;
	return 0;
}

static int hwio_release(struct inode *ino, struct file *f)
{
	struct hwio_ctx *ctx = f->private_data;

	(void)ino;
	f->private_data = NULL;
	if (ctx)
		kref_put(&ctx->ref, hwio_ctx_release);
	return 0;
}

/* read() hands userspace an 8-byte per-open token; octool stores it and echoes
 * it back in request.user_id. Accepts len >= 8 (8 for HAL, 4096 for legacy GUI)
 * without legacy scaled-offset OOB indexing. */
static ssize_t hwio_read(struct file *f, char __user *buf, size_t len, loff_t *off)
{
	struct hwio_ctx *ctx = f->private_data;

	(void)off;
	if (!ctx)
		return -EINVAL;
	if (len < sizeof(ctx->id))
		return -EINVAL;
	if (copy_to_user(buf, &ctx->id, sizeof(ctx->id)))
		return -EFAULT;
	return sizeof(ctx->id);
}

static ssize_t hwio_write(struct file *f, const char __user *buf, size_t len, loff_t *off)
{
	struct hwio_ctx *ctx = f->private_data;
	struct octool_hwio_req r;

	(void)off;
	if (!ctx)
		return -EINVAL;
	if (len != sizeof(r))
		return -EINVAL;
	if (copy_from_user(&r, buf, sizeof(r)))
		return -EFAULT;
	mutex_lock(&ctx->lock);
	dispatch(ctx, &r);
	mutex_unlock(&ctx->lock);
	return (ssize_t)sizeof(r);
}

static int hwio_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct hwio_ctx *ctx = f->private_data;
	unsigned long size;
	unsigned long pfn;
	int rc;

	if (!ctx || !ctx->mbox)
		return -EINVAL;
	if (vma->vm_end <= vma->vm_start)
		return -EINVAL;
	size = vma->vm_end - vma->vm_start;
	if (size == 0 || size > PAGE_SIZE)
		return -EINVAL;
	if (vma->vm_pgoff != 0)
		return -EINVAL;
	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;

	octool_vm_flags_set(vma, VM_DONTDUMP | VM_DONTEXPAND);
	pfn = virt_to_phys(ctx->mbox) >> PAGE_SHIFT;
	rc = remap_pfn_range(vma, vma->vm_start, pfn, size, vma->vm_page_prot);
	if (rc)
		return rc;
	kref_get(&ctx->ref);
	vma->vm_private_data = ctx;
	vma->vm_ops = &hwio_vm_ops;
	return 0;
}

/* Query supported command families without sending a hardware request. Old
 * clients continue using read/write/mmap unchanged and need not call this. */
static long hwio_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct octool_hwio_caps caps = {
		.magic = OCTOOL_CAPS_MAGIC,
		.version = OCTOOL_CAPS_VERSION,
		.size = sizeof(struct octool_hwio_caps),
		.features = OCTOOL_CAP_MSR | OCTOOL_CAP_MMIO | OCTOOL_CAP_IO |
			    OCTOOL_CAP_PCI | OCTOOL_CAP_CPU,
	};

	(void)f;
	BUILD_BUG_ON(sizeof(caps) != 32);
	if (cmd != OCTOOL_HWIO_GET_CAPS_V1)
		return -ENOTTY;
#if IS_ENABLED(CONFIG_ACPI)
	caps.features |= OCTOOL_CAP_EC;
#endif
	return copy_to_user((void __user *)arg, &caps, sizeof(caps)) ? -EFAULT : 0;
}

static const struct file_operations hwio_fops = {
	.owner		= THIS_MODULE,
	.open		= hwio_open,
	.release	= hwio_release,
	.read		= hwio_read,
	.write		= hwio_write,
	.mmap		= hwio_mmap,
	.unlocked_ioctl = hwio_ioctl,
	.llseek		= noop_llseek,
};

/* ---- module init/exit --------------------------------------------------- */
static int __init hwio_init(void)
{
	int rc;
	struct device *dev;

	rc = alloc_chrdev_region(&hwio_devt, 0, 1, DRV_NAME);
	if (rc)
		return rc;
	cdev_init(&hwio_cdev, &hwio_fops);
	hwio_cdev.owner = THIS_MODULE;
	rc = cdev_add(&hwio_cdev, hwio_devt, 1);
	if (rc)
		goto err_region;

	hwio_class = octool_class_create(DRV_NAME);
	if (IS_ERR(hwio_class)) {
		rc = PTR_ERR(hwio_class);
		hwio_class = NULL;
		goto err_cdev;
	}
	dev = device_create(hwio_class, NULL, hwio_devt, NULL, "%s", devname);
	if (IS_ERR(dev)) {
		rc = PTR_ERR(dev);
		goto err_class;
	}
	pr_info("%s: /dev/%s ready (major %d)\n", DRV_NAME, devname, MAJOR(hwio_devt));
	return 0;

err_class:
	class_destroy(hwio_class);
	hwio_class = NULL;
err_cdev:
	cdev_del(&hwio_cdev);
err_region:
	unregister_chrdev_region(hwio_devt, 1);
	return rc;
}

static void __exit hwio_exit(void)
{
	if (hwio_class) {
		device_destroy(hwio_class, hwio_devt);
		class_destroy(hwio_class);
		hwio_class = NULL;
	}
	cdev_del(&hwio_cdev);
	unregister_chrdev_region(hwio_devt, 1);
}

module_init(hwio_init);
module_exit(hwio_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("octool low-level hardware access backend (MMIO/MSR/PCI/IO/EC)");
MODULE_VERSION("2.0.1");

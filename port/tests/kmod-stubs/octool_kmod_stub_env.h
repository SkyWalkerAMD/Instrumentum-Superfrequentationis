/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Offline kernel-header double for compile-and-execute testing of the
 * production port/kmod/octool_hwio.c under simulated Linux 6.2, 6.8, and 6.17
 * API profiles. NEVER used by Kbuild or shipped in DKMS.
 */
#ifndef OCTOOL_KMOD_STUB_ENV_H
#define OCTOOL_KMOD_STUB_ENV_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#ifndef __KERNEL__
#define __KERNEL__ 1
#endif

#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;

typedef uint8_t  __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef uint64_t __u64;

typedef unsigned long vm_flags_t;

#ifndef OCTOOL_STUB_KVER_MAJOR
#define OCTOOL_STUB_KVER_MAJOR 6
#endif
#ifndef OCTOOL_STUB_KVER_MINOR
#define OCTOOL_STUB_KVER_MINOR 8
#endif
#ifndef OCTOOL_STUB_KVER_PATCH
#define OCTOOL_STUB_KVER_PATCH 0
#endif

#define KERNEL_VERSION(a, b, c) (((a) << 16) + ((b) << 8) + ((c) > 255 ? 255 : (c)))
#define LINUX_VERSION_CODE \
	KERNEL_VERSION(OCTOOL_STUB_KVER_MAJOR, OCTOOL_STUB_KVER_MINOR, OCTOOL_STUB_KVER_PATCH)

#if defined(OCTOOL_STUB_RHEL_MAJOR) && defined(OCTOOL_STUB_RHEL_MINOR)
#define RHEL_RELEASE_VERSION(a, b) (((a) << 8) + (b))
#define RHEL_RELEASE_CODE RHEL_RELEASE_VERSION(OCTOOL_STUB_RHEL_MAJOR, OCTOOL_STUB_RHEL_MINOR)
#endif

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
#define OCTOOL_STUB_HAS_VM_FLAGS_SET 1
#elif defined(RHEL_RELEASE_CODE) && defined(RHEL_RELEASE_VERSION)
#if RHEL_RELEASE_CODE >= RHEL_RELEASE_VERSION(9, 5)
#define OCTOOL_STUB_HAS_VM_FLAGS_SET 1
#endif
#endif

/* Linux x86-64 ioctl encoding matching <uapi/asm-generic/ioctl.h> */
#define _IOC_NRBITS    8
#define _IOC_TYPEBITS  8
#define _IOC_SIZEBITS  14
#define _IOC_DIRBITS   2
#define _IOC_NRSHIFT   0
#define _IOC_TYPESHIFT (_IOC_NRSHIFT + _IOC_NRBITS)
#define _IOC_SIZESHIFT (_IOC_TYPESHIFT + _IOC_TYPEBITS)
#define _IOC_DIRSHIFT  (_IOC_SIZESHIFT + _IOC_SIZEBITS)
#define _IOC_NONE      0U
#define _IOC_WRITE     1U
#define _IOC_READ      2U
#define _IOC(dir, type, nr, size) \
	(((dir)  << _IOC_DIRSHIFT) | \
	 ((type) << _IOC_TYPESHIFT) | \
	 ((nr)   << _IOC_NRSHIFT) | \
	 ((size) << _IOC_SIZESHIFT))
#define _IO(type, nr)        _IOC(_IOC_NONE, (type), (nr), 0)
#define _IOR(type, nr, size) _IOC(_IOC_READ, (type), (nr), sizeof(size))

#define __user
#define __iomem
#define __init
#define __exit
#define THIS_MODULE ((struct module *)0x1)
#define GFP_KERNEL  0xcc0U
#define PAGE_SHIFT  12
#define PAGE_SIZE   4096UL

#define VM_SHARED     0x00000008UL
#define VM_DONTEXPAND 0x00040000UL
#define VM_DONTDUMP   0x04000000UL

#define CAP_SYS_RAWIO 17
#define CAP_SYS_ADMIN 21

#define MAJOR(dev) ((unsigned int)((dev) >> 20))
#define MKDEV(ma, mi) (((dev_t)(ma) << 20) | (mi))
#define PCI_DEVFN(slot, func) ((((slot) & 0x1fU) << 3) | ((func) & 0x07U))

#define BUILD_BUG_ON(cond) ((void)sizeof(char[1 - 2 * !!(cond)]))
#define IS_ENABLED(option) (option)
#ifndef CONFIG_ACPI
#define CONFIG_ACPI 1
#endif
#ifndef CONFIG_X86
#define CONFIG_X86 1
#endif

#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))

#define module_param(name, type, perm) static const int _octool_param_##name __attribute__((unused)) = (perm)
#define MODULE_PARM_DESC(name, desc)   static const char _octool_pdesc_##name[] __attribute__((unused)) = (desc)
#define MODULE_LICENSE(x)              static const char _octool_lic[] __attribute__((unused)) = (x)
#define MODULE_DESCRIPTION(x)          static const char _octool_desc[] __attribute__((unused)) = (x)
#define MODULE_VERSION(x)              static const char _octool_ver[] __attribute__((unused)) = (x)
#define module_init(fn)                static int (*_octool_init_fn)(void) __attribute__((unused)) = (fn)
#define module_exit(fn)                static void (*_octool_exit_fn)(void) __attribute__((unused)) = (fn)
#define pr_info(...)                   ((void)0)

struct module { int unused; };
struct inode { int unused; };
struct class { const char *name; struct module *owner; int alive; };
struct device { struct class *cls; dev_t devt; char name[32]; int alive; };
struct file_operations;

/* Model real kernel struct file private_data offset shift (6.2/6.8: 0xc8, 6.17: 0x18). */
struct file {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
	unsigned char _pad0[0x18];
	void *private_data;
#else
	unsigned char _pad0[0xc8];
	void *private_data;
#endif
};

struct vm_area_struct;
struct vm_operations_struct {
	void (*open)(struct vm_area_struct *vma);
	void (*close)(struct vm_area_struct *vma);
};

/* Model Linux 6.3+ / RHEL 9.5+ const vm_flags (compile error on direct vma->vm_flags |=). */
struct vm_area_struct {
	unsigned long vm_start;
	unsigned long vm_end;
	unsigned long vm_pgoff;
	unsigned long vm_page_prot;
#ifdef OCTOOL_STUB_HAS_VM_FLAGS_SET
	union {
		const vm_flags_t vm_flags;
		vm_flags_t __vm_flags;
	};
#else
	vm_flags_t vm_flags;
#endif
	const struct vm_operations_struct *vm_ops;
	void *vm_private_data;
};

#ifdef OCTOOL_STUB_HAS_VM_FLAGS_SET
static inline void vm_flags_set(struct vm_area_struct *vma, vm_flags_t flags)
{
	vma->__vm_flags |= flags;
}
#endif

struct file_operations {
	struct module *owner;
	int (*open)(struct inode *, struct file *);
	int (*release)(struct inode *, struct file *);
	ssize_t (*read)(struct file *, char __user *, size_t, loff_t *);
	ssize_t (*write)(struct file *, const char __user *, size_t, loff_t *);
	int (*mmap)(struct file *, struct vm_area_struct *);
	long (*unlocked_ioctl)(struct file *, unsigned int, unsigned long);
	loff_t (*llseek)(struct file *, loff_t, int);
};

struct cdev {
	struct module *owner;
	const struct file_operations *ops;
	dev_t dev;
	unsigned int count;
	int added;
};

typedef struct { long long val; } atomic64_t;
#define ATOMIC64_INIT(v) { (v) }
static inline long long atomic64_inc_return(atomic64_t *v) { return ++v->val; }

struct kref { unsigned int refcount; };
static inline void kref_init(struct kref *k) { k->refcount = 1; }
static inline void kref_get(struct kref *k) { assert(k->refcount > 0); k->refcount++; }
static inline int kref_put(struct kref *k, void (*release)(struct kref *))
{
	assert(k->refcount > 0);
	if (--k->refcount == 0) {
		release(k);
		return 1;
	}
	return 0;
}

struct mutex { int locked; int inited; };
#define DEFINE_MUTEX(name) struct mutex name = { 0, 1 }
static inline void mutex_init(struct mutex *m) { m->locked = 0; m->inited = 1; }
static inline void mutex_lock(struct mutex *m) { assert(m->inited && !m->locked); m->locked = 1; }
static inline void mutex_unlock(struct mutex *m) { assert(m->inited && m->locked); m->locked = 0; }

/* ERR_PTR / IS_ERR / PTR_ERR */
#define MAX_ERRNO 4095L
static inline void *ERR_PTR(long error) { return (void *)(intptr_t)error; }
static inline long PTR_ERR(const void *ptr) { return (long)(intptr_t)ptr; }
static inline bool IS_ERR(const void *ptr)
{
	return (uintptr_t)ptr >= (uintptr_t)(-MAX_ERRNO);
}

/* CPU info double for x86 physical address width checks */
struct cpuinfo_x86 {
	u8 x86_phys_bits;
};

/* ---- Stub state controlled by kmod_stub_test.c -------------------------- */
struct stub_state {
	/* Capabilities & init/exit failure injection */
	unsigned int cap_mask;
	int fail_alloc_chrdev;
	int fail_cdev_add;
	int fail_class_create;
	int fail_device_create;
	int fail_kzalloc;
	int fail_get_page;
	int fail_copy_to_user;
	int fail_copy_from_user;
	int fail_remap_pfn;
	int fail_ioremap;

	/* Init/exit lifecycle counters */
	int chrdev_active;
	int cdev_active;
	int class_active;
	int device_active;
	unsigned int class_create_arg_count;
	unsigned int kzalloc_live;
	unsigned int page_live;
	unsigned int remap_calls;
	unsigned long last_remap_pfn;
	unsigned long last_remap_size;

	/* MMIO & smp_wmb ordering verification */
	u8 mmio_mem[65536];
	int ioremap_active;
	unsigned int ioremap_calls;
	u64 last_ioremap_phys;
	size_t last_ioremap_size;
	unsigned int readb_calls, readw_calls, readl_calls, readq_calls;
	unsigned int writeb_calls, writew_calls, writel_calls, writeq_calls;
	unsigned long *watch_mbox;
	unsigned int wmb_calls;
	unsigned long wmb_saw_done;
	unsigned long wmb_saw_result;

	/* CPU / MSR / CPUID / TSC */
	struct cpuinfo_x86 boot_cpu;
	unsigned int nr_cpus;
	unsigned int online_mask;
	int msr_err;
	u64 msr_regs[8][256];
	int smp_call_err;
	u32 cpuid_last_leaf;
	u32 cpuid_last_sub;
	u64 tsc_value;

	/* Port I/O */
	u32 io_ports[65536];

	/* PCI */
	int pci_missing;
	int pci_busy;
	int pci_cfg_size;
	int pci_err;
	u8 pci_cfg[4096];
	int pci_refs;
	int pci_locked;
	u32 pci_last_off;
	u32 pci_last_width;

	/* ACPI EC */
	int ec_err_seq[4];
	unsigned int ec_err_pos;
	unsigned int ec_calls;
	u8 ec_banks[8][256];
	u8 ec_bank;
};

static struct stub_state STUB;
static struct class stub_class_obj;
static struct device stub_device_obj;

static inline bool capable(int cap)
{
	return (STUB.cap_mask & (1U << cap)) != 0;
}

/* Allocators (model Linux 6.17 _noprof macros when >= 6.17). */
static inline void *stub_kzalloc_impl(size_t sz)
{
	void *p;
	if (STUB.fail_kzalloc)
		return NULL;
	p = calloc(1, sz);
	if (p)
		STUB.kzalloc_live++;
	return p;
}

static inline void kfree(const void *p)
{
	if (!p)
		return;
	assert(STUB.kzalloc_live > 0);
	STUB.kzalloc_live--;
	free((void *)p);
}

static inline unsigned long stub_get_zeroed_page_impl(void)
{
	void *p = NULL;
	if (STUB.fail_get_page)
		return 0;
	if (posix_memalign(&p, PAGE_SIZE, PAGE_SIZE) != 0 || !p)
		return 0;
	memset(p, 0, PAGE_SIZE);
	STUB.page_live++;
	return (unsigned long)(uintptr_t)p;
}

static inline void free_page(unsigned long addr)
{
	if (!addr)
		return;
	assert(STUB.page_live > 0);
	STUB.page_live--;
	free((void *)(uintptr_t)addr);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 17, 0)
#define kzalloc(sz, flags)      ((void)(flags), stub_kzalloc_impl(sz))
#define get_zeroed_page(flags)  ((void)(flags), stub_get_zeroed_page_impl())
#else
static inline void *kzalloc(size_t sz, unsigned int flags) { (void)flags; return stub_kzalloc_impl(sz); }
static inline unsigned long get_zeroed_page(unsigned int flags) { (void)flags; return stub_get_zeroed_page_impl(); }
#endif

static inline unsigned long copy_to_user(void __user *to, const void *from, unsigned long n)
{
	if (STUB.fail_copy_to_user || !to)
		return n;
	memcpy(to, from, n);
	return 0;
}

static inline unsigned long copy_from_user(void *to, const void __user *from, unsigned long n)
{
	if (STUB.fail_copy_from_user || !from)
		return n;
	memcpy(to, from, n);
	return 0;
}

static inline unsigned long virt_to_phys(volatile void *address)
{
	return (unsigned long)(uintptr_t)address;
}

static inline int remap_pfn_range(struct vm_area_struct *vma, unsigned long addr,
				  unsigned long pfn, unsigned long size,
				  unsigned long prot)
{
	(void)vma; (void)addr; (void)prot;
	if (STUB.fail_remap_pfn)
		return STUB.fail_remap_pfn;
	STUB.remap_calls++;
	STUB.last_remap_pfn = pfn;
	STUB.last_remap_size = size;
	return 0;
}

static inline loff_t noop_llseek(struct file *file, loff_t offset, int whence)
{
	(void)file; (void)offset; (void)whence;
	return 0;
}

/* Memory barrier & MMIO */
static inline void smp_wmb(void)
{
	STUB.wmb_calls++;
	if (STUB.watch_mbox) {
		STUB.wmb_saw_done = STUB.watch_mbox[0];
		STUB.wmb_saw_result = STUB.watch_mbox[1];
	}
}

static inline void __iomem *ioremap(u64 phys, size_t size)
{
	STUB.ioremap_calls++;
	STUB.last_ioremap_phys = phys;
	STUB.last_ioremap_size = size;
	if (STUB.fail_ioremap)
		return NULL;
	assert(size <= 0x8000U);
	STUB.ioremap_active++;
	return &STUB.mmio_mem[phys & 0x7fffU];
}

static inline void iounmap(volatile void __iomem *addr)
{
	assert(addr != NULL && STUB.ioremap_active > 0);
	STUB.ioremap_active--;
}

static inline u8 readb(const volatile void __iomem *addr)
{
	u8 v = 0; STUB.readb_calls++; memcpy(&v, (const void *)addr, 1); return v;
}
static inline u16 readw(const volatile void __iomem *addr)
{
	u16 v = 0; STUB.readw_calls++; memcpy(&v, (const void *)addr, 2); return v;
}
static inline u32 readl(const volatile void __iomem *addr)
{
	u32 v = 0; STUB.readl_calls++; memcpy(&v, (const void *)addr, 4); return v;
}
static inline u64 readq(const volatile void __iomem *addr)
{
	u64 v = 0; STUB.readq_calls++; memcpy(&v, (const void *)addr, 8); return v;
}
static inline void writeb(u8 v, volatile void __iomem *addr)
{
	STUB.writeb_calls++; memcpy((void *)addr, &v, 1);
}
static inline void writew(u16 v, volatile void __iomem *addr)
{
	STUB.writew_calls++; memcpy((void *)addr, &v, 2);
}
static inline void writel(u32 v, volatile void __iomem *addr)
{
	STUB.writel_calls++; memcpy((void *)addr, &v, 4);
}
static inline void writeq(u64 v, volatile void __iomem *addr)
{
	STUB.writeq_calls++; memcpy((void *)addr, &v, 8);
}

/* CPU / MSR / CPUID / TSC */
#define boot_cpu_data (STUB.boot_cpu)
#define nr_cpu_ids (STUB.nr_cpus)
static inline bool cpu_online(unsigned int cpu)
{
	return cpu < STUB.nr_cpus && ((STUB.online_mask & (1U << cpu)) != 0);
}
static inline unsigned int num_online_cpus(void)
{
	unsigned int c = 0, i;
	for (i = 0; i < STUB.nr_cpus; i++)
		if (STUB.online_mask & (1U << i))
			c++;
	return c;
}
static inline int rdmsr_safe_on_cpu(unsigned int cpu, u32 reg, u32 *l, u32 *h)
{
	u64 v;
	assert(cpu_online(cpu));
	if (STUB.msr_err)
		return STUB.msr_err;
	v = STUB.msr_regs[cpu & 7][reg & 0xff];
	*l = (u32)v;
	*h = (u32)(v >> 32);
	return 0;
}
static inline int wrmsr_safe_on_cpu(unsigned int cpu, u32 reg, u32 l, u32 h)
{
	assert(cpu_online(cpu));
	if (STUB.msr_err)
		return STUB.msr_err;
	STUB.msr_regs[cpu & 7][reg & 0xff] = ((u64)h << 32) | l;
	return 0;
}
static inline int smp_call_function_single(int cpu, void (*func)(void *), void *info, int wait)
{
	(void)wait;
	assert(cpu >= 0 && cpu_online((unsigned int)cpu));
	if (STUB.smp_call_err)
		return STUB.smp_call_err;
	func(info);
	return 0;
}
static inline void cpuid_count(u32 op, u32 count, u32 *eax, u32 *ebx, u32 *ecx, u32 *edx)
{
	STUB.cpuid_last_leaf = op;
	STUB.cpuid_last_sub = count;
	*eax = op ^ 0x11110000U;
	*ebx = count ^ 0x22220000U;
	*ecx = 0x33330000U | (count & 0xffffU);
	*edx = 0x44440000U | (op & 0xffffU);
}
static inline u64 rdtsc(void) { return STUB.tsc_value; }

/* Port I/O */
static inline u8 inb(u16 port)  { return (u8)STUB.io_ports[port]; }
static inline u16 inw(u16 port) { return (u16)STUB.io_ports[port]; }
static inline u32 inl(u16 port) { return STUB.io_ports[port]; }
static inline void outb(u8 v, u16 port)  { STUB.io_ports[port] = v; }
static inline void outw(u16 v, u16 port) { STUB.io_ports[port] = v; }
static inline void outl(u32 v, u16 port) { STUB.io_ports[port] = v; }

/* PCI core doubles */
struct pci_dev { int cfg_size; };
static struct pci_dev stub_pci_dev;
static inline struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int bus, unsigned int devfn)
{
	(void)domain; (void)bus; (void)devfn;
	assert(STUB.pci_refs == 0);
	if (STUB.pci_missing)
		return NULL;
	stub_pci_dev.cfg_size = STUB.pci_cfg_size;
	STUB.pci_refs++;
	return &stub_pci_dev;
}
static inline void pci_dev_put(struct pci_dev *dev)
{
	assert(dev == &stub_pci_dev && STUB.pci_refs == 1 && !STUB.pci_locked);
	STUB.pci_refs--;
}
static inline bool pci_cfg_access_trylock(struct pci_dev *dev)
{
	assert(dev == &stub_pci_dev && STUB.pci_refs == 1 && !STUB.pci_locked);
	if (STUB.pci_busy)
		return false;
	STUB.pci_locked = 1;
	return true;
}
static inline void pci_cfg_access_unlock(struct pci_dev *dev)
{
	assert(dev == &stub_pci_dev && STUB.pci_refs == 1 && STUB.pci_locked);
	STUB.pci_locked = 0;
}
static inline int pcibios_err_to_errno(int err) { return err; }
static inline int pci_read_config_byte(struct pci_dev *d, int off, u8 *v)
{
	assert(d == &stub_pci_dev && STUB.pci_locked && off >= 0 && off + 1 <= d->cfg_size);
	STUB.pci_last_off = (u32)off; STUB.pci_last_width = 1;
	if (STUB.pci_err) return STUB.pci_err;
	*v = STUB.pci_cfg[off]; return 0;
}
static inline int pci_read_config_word(struct pci_dev *d, int off, u16 *v)
{
	assert(d == &stub_pci_dev && STUB.pci_locked && off >= 0 && off + 2 <= d->cfg_size);
	STUB.pci_last_off = (u32)off; STUB.pci_last_width = 2;
	if (STUB.pci_err) return STUB.pci_err;
	memcpy(v, &STUB.pci_cfg[off], 2); return 0;
}
static inline int pci_read_config_dword(struct pci_dev *d, int off, u32 *v)
{
	assert(d == &stub_pci_dev && STUB.pci_locked && off >= 0 && off + 4 <= d->cfg_size);
	STUB.pci_last_off = (u32)off; STUB.pci_last_width = 4;
	if (STUB.pci_err) return STUB.pci_err;
	memcpy(v, &STUB.pci_cfg[off], 4); return 0;
}
static inline int pci_write_config_byte(struct pci_dev *d, int off, u8 v)
{
	assert(d == &stub_pci_dev && STUB.pci_locked && off >= 0 && off + 1 <= d->cfg_size);
	STUB.pci_last_off = (u32)off; STUB.pci_last_width = 1;
	if (STUB.pci_err) return STUB.pci_err;
	STUB.pci_cfg[off] = v; return 0;
}
static inline int pci_write_config_word(struct pci_dev *d, int off, u16 v)
{
	assert(d == &stub_pci_dev && STUB.pci_locked && off >= 0 && off + 2 <= d->cfg_size);
	STUB.pci_last_off = (u32)off; STUB.pci_last_width = 2;
	if (STUB.pci_err) return STUB.pci_err;
	memcpy(&STUB.pci_cfg[off], &v, 2); return 0;
}
static inline int pci_write_config_dword(struct pci_dev *d, int off, u32 v)
{
	assert(d == &stub_pci_dev && STUB.pci_locked && off >= 0 && off + 4 <= d->cfg_size);
	STUB.pci_last_off = (u32)off; STUB.pci_last_width = 4;
	if (STUB.pci_err) return STUB.pci_err;
	memcpy(&STUB.pci_cfg[off], &v, 4); return 0;
}

/* ACPI EC doubles */
static inline int stub_ec_next_err(void)
{
	if (STUB.ec_err_pos < 4)
		return STUB.ec_err_seq[STUB.ec_err_pos++];
	return 0;
}
static inline int ec_read(u8 addr, u8 *val)
{
	int rc = stub_ec_next_err();
	STUB.ec_calls++;
	*val = rc ? 0xeeU : STUB.ec_banks[STUB.ec_bank & 7][addr];
	return rc;
}
static inline int ec_write(u8 addr, u8 val)
{
	int rc = stub_ec_next_err();
	STUB.ec_calls++;
	if (!rc) {
		if (addr == 0xffU)
			STUB.ec_bank = val;
		else
			STUB.ec_banks[STUB.ec_bank & 7][addr] = val;
	}
	return rc;
}

/* Char device / class / device lifecycle doubles */
static inline int alloc_chrdev_region(dev_t *dev, unsigned baseminor, unsigned count, const char *name)
{
	(void)baseminor; (void)count; (void)name;
	if (STUB.fail_alloc_chrdev)
		return STUB.fail_alloc_chrdev;
	*dev = MKDEV(241, 0);
	STUB.chrdev_active = 1;
	return 0;
}
static inline void unregister_chrdev_region(dev_t from, unsigned count)
{
	(void)from; (void)count;
	assert(STUB.chrdev_active == 1);
	STUB.chrdev_active = 0;
}
static inline void cdev_init(struct cdev *cdev, const struct file_operations *fops)
{
	memset(cdev, 0, sizeof(*cdev));
	cdev->ops = fops;
}
static inline int cdev_add(struct cdev *p, dev_t dev, unsigned count)
{
	if (STUB.fail_cdev_add)
		return STUB.fail_cdev_add;
	p->dev = dev; p->count = count; p->added = 1;
	STUB.cdev_active = 1;
	return 0;
}
static inline void cdev_del(struct cdev *p)
{
	assert(STUB.cdev_active == 1 && p->added == 1);
	p->added = 0;
	STUB.cdev_active = 0;
}

/* Strictly enforce Linux 6.4 class_create signature split at compile time! */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
static inline struct class *class_create(const char *name)
{
	STUB.class_create_arg_count = 1;
	if (STUB.fail_class_create)
		return ERR_PTR(STUB.fail_class_create);
	stub_class_obj.name = name;
	stub_class_obj.owner = NULL;
	stub_class_obj.alive = 1;
	STUB.class_active = 1;
	return &stub_class_obj;
}
#else
static inline struct class *class_create(struct module *owner, const char *name)
{
	STUB.class_create_arg_count = 2;
	if (STUB.fail_class_create)
		return ERR_PTR(STUB.fail_class_create);
	stub_class_obj.name = name;
	stub_class_obj.owner = owner;
	stub_class_obj.alive = 1;
	STUB.class_active = 1;
	return &stub_class_obj;
}
#endif

static inline void class_destroy(struct class *cls)
{
	assert(cls == &stub_class_obj && !IS_ERR(cls) && STUB.class_active == 1);
	stub_class_obj.alive = 0;
	STUB.class_active = 0;
}

static inline struct device *device_create(struct class *cls, struct device *parent,
					   dev_t devt, void *drvdata, const char *fmt, ...)
{
	(void)parent; (void)drvdata; (void)fmt;
	assert(cls == &stub_class_obj && STUB.class_active == 1);
	if (STUB.fail_device_create)
		return ERR_PTR(STUB.fail_device_create);
	stub_device_obj.cls = cls;
	stub_device_obj.devt = devt;
	stub_device_obj.alive = 1;
	STUB.device_active = 1;
	return &stub_device_obj;
}

static inline void device_destroy(struct class *cls, dev_t devt)
{
	assert(cls == &stub_class_obj && stub_device_obj.devt == devt && STUB.device_active == 1);
	stub_device_obj.alive = 0;
	STUB.device_active = 0;
}

#endif /* OCTOOL_KMOD_STUB_ENV_H */

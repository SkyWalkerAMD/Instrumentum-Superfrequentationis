// SPDX-License-Identifier: GPL-2.0
/*
 * octool_hwio.c - userspace hardware-access layer. See octool_hwio.h.
 *
 * Backend selection per family:
 *   - If the octool_hwio module reports a usable capability, that family goes
 *     through it. Loading/trust, device permissions and operation success must still
 *     be verified on the target; a signing certificate alone is insufficient.
 *   - Otherwise, when not locked down, direct userspace paths are used.
 *   - Under lockdown with no module, the family reports HWIO_BE_NONE and its
 *     ops return -EPERM.
 */
#include "octool_hwio.h"
#include "../abi/octool_hwio_abi.h"
#include "../abi/octool_hwio_caps.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/ioctl.h>

#if defined(__x86_64__) || defined(__i386__)
#include <sys/io.h>	/* iopl, inb/outb - direct port I/O fallback */
#define HAVE_PORT_IO 1
#endif

#define HWIO_DEFAULT_POLL_LIMIT 100000000UL

#if defined(__GNUC__) || defined(__clang__)
typedef uint16_t __attribute__((aligned(1))) hwio_u16_ua;
typedef uint32_t __attribute__((aligned(1))) hwio_u32_ua;
typedef uint64_t __attribute__((aligned(1))) hwio_u64_ua;
#else
typedef uint16_t hwio_u16_ua;
typedef uint32_t hwio_u32_ua;
typedef uint64_t hwio_u64_ua;
#endif

static int neg_errno_or_eio(void)
{
	return errno > 0 ? -errno : -EIO;
}

struct hwio {
	struct hwio_transport t;	/* module or reference transport */
	int have_module;
	int using_mod_transport;
	uint64_t module_features;
	int locked_down;
	struct hwio_diag diag;
	enum hwio_backend be[HWIO_FAM__COUNT];

	/* direct-path state (lazily set up) */
	int mem_fd;			/* /dev/mem */
};

/* ---- lockdown detection ------------------------------------------------- */
int hwio_is_locked_down(void)
{
	FILE *f = fopen("/sys/kernel/security/lockdown", "r");
	char buf[128];
	int locked = 0;

	if (!f)
		return 0;	/* file absent => lockdown LSM not active */
	if (fgets(buf, sizeof(buf), f)) {
		/* format: "none [integrity] confidentiality" - active mode in [] */
		char *l = strchr(buf, '[');
		if (l && strncmp(l, "[none]", 6) != 0)
			locked = 1;
	}
	fclose(f);
	return locked;
}

/* ---- module transport --------------------------------------------------- */
struct mod_ctx {
	int fd;
	volatile uint64_t *mbox;	/* mmap'd page */
	size_t mbox_length;
	uint64_t id;
	unsigned long poll_limit;
};

static int mod_submit(void *vctx, const void *req96, uint64_t *out, size_t words)
{
	struct mod_ctx *c = vctx;
	const struct octool_hwio_req *rq = req96;
	struct octool_hwio_req r;
	size_t i;
	ssize_t written;
	uint64_t done;
	unsigned long spins = 0;
	unsigned long limit;

	if (!c || !rq || !out || !c->mbox || c->fd < 0)
		return -EINVAL;
	if (words > c->mbox_length / sizeof(uint64_t))
		return -EINVAL;

	r = *rq;
	/* CPU operations use user_id as the requested CPU, not the open token.
	 * Keep the legacy token unchanged on the MMIO wire path. */
	if (r.cmd != OCTOOL_OP_RD_MSR && r.cmd != OCTOOL_OP_WR_MSR &&
	    r.cmd != OCTOOL_OP_CPUID && r.cmd != OCTOOL_OP_RD_TSC)
		r.user_id = c->id;
	__atomic_store_n(&c->mbox[OCTOOL_MBOX_DONE], 0, __ATOMIC_RELEASE);
	written = write(c->fd, &r, sizeof(r));
	if (written != (ssize_t)sizeof(r))
		return written < 0 ? neg_errno_or_eio() : -EIO;
	/* module fills the mailbox from inside write(); poll defensively */
	limit = c->poll_limit ? c->poll_limit : HWIO_DEFAULT_POLL_LIMIT;
	while ((done = __atomic_load_n(&c->mbox[OCTOOL_MBOX_DONE], __ATOMIC_ACQUIRE)) == 0) {
		if (++spins >= limit)
			return -ETIMEDOUT;
	}
	/* Accept only success or the module's documented negative errno encoding.
	 * Other nonzero values are not evidence of a completed request. */
	{
		int32_t st = (int32_t)(done >> 32);
		if ((uint32_t)done != 1 || st > 0 || st < -4095)
			return -EPROTO;
		if (st)
			return st;
	}
	for (i = 0; i < words; i++)
		out[i] = __atomic_load_n(&c->mbox[i], __ATOMIC_RELAXED);
	return 0;
}

static void mod_close(void *vctx)
{
	struct mod_ctx *c = vctx;

	if (!c)
		return;
	if (c->mbox && c->mbox != MAP_FAILED) {
		munmap((void *)c->mbox, c->mbox_length);
		c->mbox = NULL;
	}
	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
	free(c);
}

static int module_transport(const char *dev_path, struct hwio_transport *t,
			    uint64_t *features, int legacy_mmio,
			    enum hwio_module_stage *stage)
{
	struct mod_ctx *c;
	struct octool_hwio_caps caps = {0};
	char path[256];
	long pg = sysconf(_SC_PAGESIZE);
	ssize_t n;

	*features = 0;
	*stage = HWIO_MOD_OPEN_FAILED;
	if (pg <= 0)
		return -EINVAL;
	if (!dev_path) {
		snprintf(path, sizeof(path), "/dev/%s", OCTOOL_HWIO_DEV);
		dev_path = path;
	}
	c = calloc(1, sizeof(*c));
	if (!c)
		return -ENOMEM;
	c->fd = -1;
	c->poll_limit = HWIO_DEFAULT_POLL_LIMIT;
	c->fd = open(dev_path, O_RDWR | O_CLOEXEC);
	if (c->fd < 0) {
		int rc = neg_errno_or_eio();
		free(c);
		return rc;
	}
	if (legacy_mmio) {
		/* Explicit parity-only opt-in, never selected automatically by GUI. */
		*features = OCTOOL_CAP_MMIO;
	} else {
		int rc = ioctl(c->fd, OCTOOL_HWIO_GET_CAPS_V1, &caps);
		if (rc != 0 || caps.magic != OCTOOL_CAPS_MAGIC ||
		    caps.version != OCTOOL_CAPS_VERSION || caps.size != sizeof(caps) ||
		    caps.reserved[0] || caps.reserved[1] || !(caps.features & OCTOOL_CAP_ALL)) {
			rc = rc < 0 ? neg_errno_or_eio() : -EPROTO;
			*stage = HWIO_MOD_CAPS_FAILED;
			mod_close(c);
			return rc;
		}
		*features = caps.features;
	}
	c->mbox_length = (size_t)pg;
	c->mbox = mmap(NULL, c->mbox_length, PROT_READ | PROT_WRITE, MAP_SHARED, c->fd, 0);
	if (c->mbox == MAP_FAILED) {
		int rc = neg_errno_or_eio();
		*features = 0;
		*stage = HWIO_MOD_MAP_FAILED;
		mod_close(c);
		return rc;
	}
	n = read(c->fd, &c->id, sizeof(c->id));	/* fetch per-open token */
	if (n != (ssize_t)sizeof(c->id)) {
		int rc = n < 0 ? neg_errno_or_eio() : -EIO;
		*features = 0;
		*stage = HWIO_MOD_TOKEN_FAILED;
		mod_close(c);
		return rc;
	}
	t->ctx = c;
	t->submit = mod_submit;
	t->close = mod_close;
	t->name = legacy_mmio ? "legacy-module(MMIO-only)" : "module(caps-v1)";
	*stage = HWIO_MOD_READY;
	return 0;
}

/* ---- request helpers ---------------------------------------------------- */
static void req_init(struct octool_hwio_req *r, uint64_t cmd)
{
	memset(r, 0, sizeof(*r));
	r->cmd = cmd;
}

static int via_module(hwio_t *h, struct octool_hwio_req *r,
		      uint64_t *out, size_t words)
{
	if (!h || !h->t.submit)
		return -EINVAL;
	return h->t.submit(h->t.ctx, r, out, words);
}

/* ---- direct fallbacks --------------------------------------------------- */
static int direct_rdmsr(unsigned cpu, uint32_t reg, uint64_t *val)
{
	char p[64];
	int fd, rc = 0;
	ssize_t n;

	snprintf(p, sizeof(p), "/dev/cpu/%u/msr", cpu);
	fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return neg_errno_or_eio();
	n = pread(fd, val, 8, reg);
	if (n != 8)
		rc = n < 0 ? neg_errno_or_eio() : -EIO;
	close(fd);
	return rc;
}

static int direct_wrmsr(unsigned cpu, uint32_t reg, uint64_t val)
{
	char p[64];
	int fd, rc = 0;
	ssize_t n;

	snprintf(p, sizeof(p), "/dev/cpu/%u/msr", cpu);
	fd = open(p, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return neg_errno_or_eio();
	n = pwrite(fd, &val, 8, reg);
	if (n != 8)
		rc = n < 0 ? neg_errno_or_eio() : -EIO;
	close(fd);
	return rc;
}

static int direct_mem(hwio_t *h, uint64_t phys, int width, uint64_t *val, int write_op)
{
	long pg = sysconf(_SC_PAGESIZE);
	void *map;

	if (pg <= 0)
		return -EINVAL;
	const uint64_t page_mask = (uint64_t)pg - 1;
	off_t base = (off_t)(phys & ~page_mask);
	size_t off = (size_t)(phys & page_mask);
	size_t length = off + (size_t)width;

	if (base < 0)
		return -EINVAL;
	if (h->mem_fd < 0) {
		h->mem_fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
		if (h->mem_fd < 0)
			return neg_errno_or_eio();
	}
	/* mmap rounds the length up; include the second page for a crossing read.
	 * Do not split one MMIO operation into several hardware transactions. */
	map = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, h->mem_fd, base);
	if (map == MAP_FAILED)
		return neg_errno_or_eio();
	volatile void *p = (char *)map + off;
	if (write_op) {
		switch (width) {
		case 1: *(volatile uint8_t *)p = (uint8_t)*val; break;
		case 2: *(volatile hwio_u16_ua *)p = (uint16_t)*val; break;
		case 4: *(volatile hwio_u32_ua *)p = (uint32_t)*val; break;
		case 8: *(volatile hwio_u64_ua *)p = *val; break;
		default: munmap(map, length); return -EINVAL;
		}
	} else {
		switch (width) {
		case 1: *val = *(volatile uint8_t *)p; break;
		case 2: *val = *(volatile hwio_u16_ua *)p; break;
		case 4: *val = *(volatile hwio_u32_ua *)p; break;
		case 8: *val = *(volatile hwio_u64_ua *)p; break;
		default: munmap(map, length); return -EINVAL;
		}
	}
	munmap(map, length);
	return 0;
}

static int direct_pci_read(uint8_t bus, uint8_t dev, uint8_t fn,
			   uint16_t off, int width, uint32_t *val)
{
	char p[96];
	int fd;
	uint32_t v = 0;
	ssize_t n;

	snprintf(p, sizeof(p), "/sys/bus/pci/devices/0000:%02x:%02x.%u/config",
		 bus, dev, fn);
	fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return neg_errno_or_eio();
	n = pread(fd, &v, (size_t)width, off);
	if (n != width) {
		int rc = n < 0 ? neg_errno_or_eio() : -EIO;
		close(fd);
		return rc;
	}
	close(fd);
	*val = v;
	return 0;
}

static int direct_pci_write(uint8_t bus, uint8_t dev, uint8_t fn,
			    uint16_t off, int width, uint32_t val)
{
	char p[96];
	int fd, rc = 0;
	ssize_t n;

	snprintf(p, sizeof(p), "/sys/bus/pci/devices/0000:%02x:%02x.%u/config",
		 bus, dev, fn);
	fd = open(p, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return neg_errno_or_eio();
	n = pwrite(fd, &val, (size_t)width, off);
	if (n != width)
		rc = n < 0 ? neg_errno_or_eio() : -EIO;
	close(fd);
	return rc;
}

#ifdef HAVE_PORT_IO
static int ensure_iopl(void)
{
	/* I/O permission is per OS thread and may have been revoked since a
	 * previous call. A serialized handle may move between threads. */
	if (iopl(3) != 0)
		return neg_errno_or_eio();
	return 0;
}
#endif

/* ---- backend planning --------------------------------------------------- */
static void plan_backends(hwio_t *h)
{
	static const uint64_t caps[] = {
		OCTOOL_CAP_MSR, OCTOOL_CAP_MMIO, OCTOOL_CAP_IO,
		OCTOOL_CAP_PCI, OCTOOL_CAP_EC, OCTOOL_CAP_CPU,
	};
	int i;
	enum hwio_backend b;

	if (h->have_module)
		b = HWIO_BE_MODULE;
	else if (!h->locked_down)
		b = HWIO_BE_DIRECT;
	else
		b = HWIO_BE_NONE;
	for (i = 0; i < HWIO_FAM__COUNT; i++) {
		h->be[i] = b;
		if (h->have_module && !(h->module_features & caps[i]))
			h->be[i] = HWIO_BE_NONE;
	}
	/* There has never been a generic direct EC implementation. */
	if (h->be[HWIO_FAM_EC] == HWIO_BE_DIRECT)
		h->be[HWIO_FAM_EC] = HWIO_BE_NONE;

	/* CPUID/TSC/cores can always be answered locally without privilege, so
	 * never mark that family unavailable. */
	if (h->be[HWIO_FAM_CPU] == HWIO_BE_NONE)
		h->be[HWIO_FAM_CPU] = HWIO_BE_DIRECT;
}

/* ---- open/close --------------------------------------------------------- */
static hwio_t *open_device(const char *dev_path, int legacy_mmio)
{
	hwio_t *h = calloc(1, sizeof(*h));
	enum hwio_module_stage stage = HWIO_MOD_OPEN_FAILED;
	int rc;

	if (!h)
		return NULL;
	h->mem_fd = -1;
	h->locked_down = hwio_is_locked_down();
	h->diag.locked_down = h->locked_down;
	h->diag.legacy_mmio_only = legacy_mmio ? 1 : 0;
	rc = module_transport(dev_path, &h->t, &h->module_features, legacy_mmio, &stage);
	h->diag.module_stage = stage;
	h->diag.module_error = rc;
	h->diag.module_features = h->module_features;
	if (rc == 0) {
		h->have_module = 1;
		h->using_mod_transport = 1;
	}
	plan_backends(h);
	return h;
}

hwio_t *hwio_open(const char *dev_path)
{
	return open_device(dev_path, 0);
}

hwio_t *hwio_open_legacy_mmio(const char *dev_path)
{
	return open_device(dev_path, 1);
}

hwio_t *hwio_open_transport(const struct hwio_transport *t)
{
	hwio_t *h;

	if (!t || !t->submit)
		return NULL;
	h = calloc(1, sizeof(*h));
	if (!h)
		return NULL;
	h->mem_fd = -1;
	h->t = *t;
	h->have_module = 1;	/* an explicit transport behaves like the module */
	h->module_features = OCTOOL_CAP_ALL;
	h->diag.module_stage = HWIO_MOD_NOT_TRIED;
	h->diag.module_error = 0;
	h->diag.module_features = h->module_features;
	plan_backends(h);
	return h;
}

void hwio_close(hwio_t *h)
{
	if (!h)
		return;
	if (h->t.close) {
		h->t.close(h->t.ctx);
		h->t.close = NULL;
		h->t.ctx = NULL;
	}
	if (h->mem_fd >= 0) {
		close(h->mem_fd);
		h->mem_fd = -1;
	}
	free(h);
}

int hwio_get_diag(const hwio_t *h, struct hwio_diag *out)
{
	if (!h || !out)
		return -EINVAL;
	*out = h->diag;
	return 0;
}

void hwio_set_poll_limit(hwio_t *h, unsigned long max_polls)
{
	if (!h || !h->using_mod_transport || !h->t.ctx)
		return;
	((struct mod_ctx *)h->t.ctx)->poll_limit =
		max_polls ? max_polls : HWIO_DEFAULT_POLL_LIMIT;
}

enum hwio_backend hwio_backend_for(hwio_t *h, enum hwio_family fam)
{
	if (!h || fam >= HWIO_FAM__COUNT)
		return HWIO_BE_NONE;
	return h->be[fam];
}

const char *hwio_backend_str(enum hwio_backend b)
{
	switch (b) {
	case HWIO_BE_MODULE: return "module";
	case HWIO_BE_DIRECT: return "direct";
	default: return "none";
	}
}

/* ---- operations --------------------------------------------------------- */
#define WORDS 5	/* enough for CPUID's four dwords */

int hwio_rdmsr(hwio_t *h, unsigned cpu, uint32_t reg, uint64_t *val)
{
	if (!h || !val)
		return -EINVAL;
	if (h->be[HWIO_FAM_MSR] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS]; int rc;
		req_init(&r, OCTOOL_OP_RD_MSR); r.user_id = cpu; r.data0 = reg;
		rc = via_module(h, &r, m, WORDS);
		if (!rc) *val = m[OCTOOL_MBOX_RESULT];
		return rc;
	}
	if (h->be[HWIO_FAM_MSR] == HWIO_BE_DIRECT)
		return direct_rdmsr(cpu, reg, val);
	return -EPERM;
}

int hwio_wrmsr(hwio_t *h, unsigned cpu, uint32_t reg, uint64_t val)
{
	if (!h)
		return -EINVAL;
	if (h->be[HWIO_FAM_MSR] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS];
		req_init(&r, OCTOOL_OP_WR_MSR); r.user_id = cpu; r.data0 = reg; r.data1 = val;
		return via_module(h, &r, m, WORDS);
	}
	if (h->be[HWIO_FAM_MSR] == HWIO_BE_DIRECT)
		return direct_wrmsr(cpu, reg, val);
	return -EPERM;
}

static uint64_t mmio_read_op(int w)
{
	switch (w) { case 1: return OCTOOL_OP_RD_MEM8; case 2: return OCTOOL_OP_RD_MEM16;
	case 4: return OCTOOL_OP_RD_MEM32; case 8: return OCTOOL_OP_RD_MEM64; } return 0;
}
static uint64_t mmio_write_op(int w)
{
	switch (w) { case 1: return OCTOOL_OP_WR_MEM8; case 2: return OCTOOL_OP_WR_MEM16;
	case 4: return OCTOOL_OP_WR_MEM32; case 8: return OCTOOL_OP_WR_MEM64; } return 0;
}

int hwio_mem_read(hwio_t *h, uint64_t phys, int width, uint64_t *val)
{
	uint64_t op = mmio_read_op(width);

	if (!h || !val || !op || phys > UINT64_MAX - (uint64_t)(width - 1)) return -EINVAL;
	if (h->be[HWIO_FAM_MMIO] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS]; int rc;
		req_init(&r, op); r.data0 = phys;
		rc = via_module(h, &r, m, WORDS);
		if (!rc) *val = m[OCTOOL_MBOX_RESULT];
		return rc;
	}
	if (h->be[HWIO_FAM_MMIO] == HWIO_BE_DIRECT)
		return direct_mem(h, phys, width, val, 0);
	return -EPERM;
}

int hwio_mem_write(hwio_t *h, uint64_t phys, int width, uint64_t val)
{
	uint64_t op = mmio_write_op(width);

	if (!h || !op || phys > UINT64_MAX - (uint64_t)(width - 1)) return -EINVAL;
	if (h->be[HWIO_FAM_MMIO] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS];
		req_init(&r, op); r.data0 = phys; r.data1 = val;
		return via_module(h, &r, m, WORDS);
	}
	if (h->be[HWIO_FAM_MMIO] == HWIO_BE_DIRECT)
		return direct_mem(h, phys, width, &val, 1);
	return -EPERM;
}

int hwio_io_read(hwio_t *h, uint16_t port, int width, uint32_t *val)
{
	uint64_t op = width == 1 ? OCTOOL_OP_IN_8 : width == 2 ? OCTOOL_OP_IN_16 :
		      width == 4 ? OCTOOL_OP_IN_32 : 0;

	if (!h || !val || !op || (uint32_t)port + (uint32_t)width > 0x10000U)
		return -EINVAL;
	if (h->be[HWIO_FAM_IO] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS]; int rc;
		req_init(&r, op); r.data0 = port;
		rc = via_module(h, &r, m, WORDS);
		if (!rc) *val = (uint32_t)m[OCTOOL_MBOX_RESULT];
		return rc;
	}
#ifdef HAVE_PORT_IO
	if (h->be[HWIO_FAM_IO] == HWIO_BE_DIRECT) {
		int rc = ensure_iopl();
		if (rc) return rc;
		switch (width) { case 1: *val = inb(port); break; case 2: *val = inw(port); break;
		default: *val = inl(port); } return 0;
	}
#endif
	return -EPERM;
}

int hwio_io_write(hwio_t *h, uint16_t port, int width, uint32_t val)
{
	uint64_t op = width == 1 ? OCTOOL_OP_OUT_8 : width == 2 ? OCTOOL_OP_OUT_16 :
		      width == 4 ? OCTOOL_OP_OUT_32 : 0;

	if (!h || !op || (uint32_t)port + (uint32_t)width > 0x10000U)
		return -EINVAL;
	if (h->be[HWIO_FAM_IO] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS];
		req_init(&r, op); r.data0 = port; r.data1 = val;
		return via_module(h, &r, m, WORDS);
	}
#ifdef HAVE_PORT_IO
	if (h->be[HWIO_FAM_IO] == HWIO_BE_DIRECT) {
		int rc = ensure_iopl();
		if (rc) return rc;
		switch (width) { case 1: outb((uint8_t)val, port); break;
		case 2: outw((uint16_t)val, port); break; default: outl(val, port); }
		return 0;
	}
#endif
	return -EPERM;
}

static int valid_pci(uint8_t dev, uint8_t fn, uint16_t off, int width)
{
	/* Domain 0 conventional (0x00..0xff) and PCIe extended (0x100..0xfff)
	 * config space. Validate width, BDF bounds, 4 KiB ceiling, and natural
	 * alignment before either backend runs. */
	return (width == 1 || width == 2 || width == 4) &&
	       dev < 32 && fn < 8 && off < 4096 &&
	       (uint32_t)off + (uint32_t)width <= 4096U &&
	       !(off & (width - 1));
}

int hwio_pci_read(hwio_t *h, uint8_t bus, uint8_t dev, uint8_t fn,
		  uint16_t off, int width, uint32_t *val)
{
	if (!h || !val || !valid_pci(dev, fn, off, width)) return -EINVAL;
	if (h->be[HWIO_FAM_PCI] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS]; int rc;
		req_init(&r, OCTOOL_OP_PCI_RD);
		r.data0 = bus; r.data1 = dev; r.data2 = fn; r.data3 = off; r.data4 = (uint64_t)width;
		rc = via_module(h, &r, m, WORDS);
		if (!rc) *val = (uint32_t)m[OCTOOL_MBOX_RESULT];
		return rc;
	}
	if (h->be[HWIO_FAM_PCI] == HWIO_BE_DIRECT)
		return direct_pci_read(bus, dev, fn, off, width, val);
	return -EPERM;
}

int hwio_pci_write(hwio_t *h, uint8_t bus, uint8_t dev, uint8_t fn,
		   uint16_t off, int width, uint32_t val)
{
	if (!h || !valid_pci(dev, fn, off, width)) return -EINVAL;
	if (h->be[HWIO_FAM_PCI] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS];
		req_init(&r, OCTOOL_OP_PCI_WR);
		r.data0 = bus; r.data1 = dev; r.data2 = fn; r.data3 = off;
		r.data4 = (uint64_t)width; r.data5 = val;
		return via_module(h, &r, m, WORDS);
	}
	if (h->be[HWIO_FAM_PCI] == HWIO_BE_DIRECT)
		return direct_pci_write(bus, dev, fn, off, width, val);
	return -EPERM;
}

int hwio_ec_read(hwio_t *h, uint8_t index, uint8_t *val)
{
	if (!h || !val)
		return -EINVAL;
	if (h->be[HWIO_FAM_EC] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS]; int rc;
		req_init(&r, OCTOOL_OP_EC_RD); r.data0 = index;
		rc = via_module(h, &r, m, WORDS);
		if (!rc) *val = (uint8_t)m[OCTOOL_MBOX_RESULT];
		return rc;
	}
	return -EPERM;	/* no safe generic direct EC path */
}

int hwio_ec_write(hwio_t *h, uint8_t index, uint8_t val)
{
	if (!h)
		return -EINVAL;
	if (h->be[HWIO_FAM_EC] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS];
		req_init(&r, OCTOOL_OP_EC_WR); r.data0 = index; r.data1 = val;
		return via_module(h, &r, m, WORDS);
	}
	return -EPERM;
}

int hwio_ec_bank_read(hwio_t *h, uint8_t bank, uint8_t index, uint8_t *val)
{
	if (!h || !val)
		return -EINVAL;
	if (h->be[HWIO_FAM_EC] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS]; int rc;
		req_init(&r, OCTOOL_OP_EC_BANK_RD);
		r.data0 = index;
		r.data1 = bank;
		rc = via_module(h, &r, m, WORDS);
		if (!rc) *val = (uint8_t)m[OCTOOL_MBOX_RESULT];
		return rc;
	}
	return -EPERM;	/* no safe generic direct EC path */
}

int hwio_ec_bank_write(hwio_t *h, uint8_t bank, uint8_t index, uint8_t val)
{
	if (!h)
		return -EINVAL;
	if (h->be[HWIO_FAM_EC] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS];
		req_init(&r, OCTOOL_OP_EC_BANK_WR);
		r.data0 = index;
		r.data1 = bank;
		r.data2 = val;
		return via_module(h, &r, m, WORDS);
	}
	return -EPERM;
}

int hwio_cpuid(hwio_t *h, unsigned cpu, uint32_t leaf, uint32_t subleaf, uint32_t out[4])
{
	if (!h || !out)
		return -EINVAL;
	if (h->be[HWIO_FAM_CPU] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS]; int rc;
		req_init(&r, OCTOOL_OP_CPUID); r.user_id = cpu; r.data0 = leaf; r.data1 = subleaf;
		rc = via_module(h, &r, m, WORDS);
		if (!rc) { out[0]=(uint32_t)m[OCTOOL_MBOX_RESULT]; out[1]=(uint32_t)m[OCTOOL_MBOX_RESULT2];
			   out[2]=(uint32_t)m[OCTOOL_MBOX_RESULT3]; out[3]=(uint32_t)m[OCTOOL_MBOX_RESULT4]; }
		return rc;
	}
#if defined(__x86_64__) || defined(__i386__)
	{
		uint32_t a=leaf,b=0,c=subleaf,d=0;
		__asm__ volatile("cpuid":"+a"(a),"+b"(b),"+c"(c),"+d"(d));
		out[0]=a; out[1]=b; out[2]=c; out[3]=d;
		return 0;	/* runs on the calling CPU; caller pins if needed */
	}
#else
	return -ENOSYS;
#endif
}

int hwio_rdtsc(hwio_t *h, unsigned cpu, uint64_t *tsc)
{
	if (!h || !tsc)
		return -EINVAL;
	if (h->be[HWIO_FAM_CPU] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS]; int rc;
		req_init(&r, OCTOOL_OP_RD_TSC); r.user_id = cpu;
		rc = via_module(h, &r, m, WORDS);
		if (!rc) *tsc = m[OCTOOL_MBOX_RESULT];
		return rc;
	}
#if defined(__x86_64__) || defined(__i386__)
	{
		uint32_t lo,hi;
		__asm__ volatile("rdtsc":"=a"(lo),"=d"(hi));
		*tsc = ((uint64_t)hi<<32)|lo;
		return 0;
	}
#else
	return -ENOSYS;
#endif
}

int hwio_cpu_cores(hwio_t *h, unsigned *cores)
{
	if (!h || !cores)
		return -EINVAL;
	if (h->be[HWIO_FAM_CPU] == HWIO_BE_MODULE) {
		struct octool_hwio_req r; uint64_t m[WORDS]; int rc;
		req_init(&r, OCTOOL_OP_CPU_CORES);
		rc = via_module(h, &r, m, WORDS);
		if (!rc) *cores = (unsigned)m[OCTOOL_MBOX_RESULT];
		return rc;
	}
	{
		long n = sysconf(_SC_NPROCESSORS_ONLN);
		if (n < 0) return neg_errno_or_eio();
		*cores = (unsigned)n;
		return 0;
	}
}

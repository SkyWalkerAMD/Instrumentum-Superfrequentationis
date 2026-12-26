// SPDX-License-Identifier: GPL-2.0
/* Exercise the real device transport through syscall interposition. No device
 * is opened and no hardware instruction/physical-memory access is executed. */
#include "../hal/octool_hwio.h"
#include "../abi/octool_hwio_abi.h"
#include "../abi/octool_hwio_caps.h"
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static uint64_t mailbox[1024];
static struct octool_hwio_req last;
static int direct_mode, open_fail_errno;
static int mmap_fail_errno;
static int short_io, write_fail_errno, write_zero_errno;
static int no_complete, reply_error;
static unsigned fortified_reads;
static unsigned io_calls, closes, unmaps;
static unsigned queries, mappings;
static int query_return, query_errno = ENOTTY;
static struct octool_hwio_caps caps_reply = {
    .magic = OCTOOL_CAPS_MAGIC, .version = OCTOOL_CAPS_VERSION,
    .size = sizeof(struct octool_hwio_caps), .features = OCTOOL_CAP_ALL
};
_Static_assert(sizeof(struct octool_hwio_caps) == 32, "caps size is fixed");
_Static_assert(offsetof(struct octool_hwio_caps, features) == 8, "caps features offset");
_Static_assert(OCTOOL_HWIO_GET_CAPS_V1 == 0x80204f80UL, "x86-64 ioctl encoding");
static ssize_t token_read = 8;
static uint64_t forced_done;
static size_t memory_length;
static const uint64_t token = 71;

int __wrap_open(const char *path, int flags, ...)
{
    (void)flags;
    ++io_calls;
    if (open_fail_errno && !strcmp(path, "/dev/mydev")) {
        errno = open_fail_errno;
        return -1;
    }
    if (direct_mode && !strcmp(path, "/dev/mydev")) { errno = ENOENT; return -1; }
    return 600;
}
int __wrap_close(int fd) { assert(fd == 600); ++closes; return 0; }
int __wrap_ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    assert(fd == 600 && request == OCTOOL_HWIO_GET_CAPS_V1);
    ++queries; ++io_calls;
    if (query_return < 0) { errno = query_errno; return -1; }
    va_start(ap, request);
    struct octool_hwio_caps *caps = va_arg(ap, struct octool_hwio_caps *);
    va_end(ap);
    *caps = caps_reply;
    return query_return;
}
void *__wrap_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off)
{
    (void)addr; (void)prot; (void)flags; (void)off;
    ++io_calls;
    ++mappings;
    assert(len == (memory_length ? memory_length : (size_t)sysconf(_SC_PAGESIZE)));
    assert(fd == 600);
    if (mmap_fail_errno) {
        errno = mmap_fail_errno;
        return MAP_FAILED;
    }
    return mailbox;
}
int __wrap_munmap(void *addr, size_t length)
{
    assert(addr == mailbox);
    assert(length == (memory_length ? memory_length : (size_t)sysconf(_SC_PAGESIZE)));
    ++unmaps; return 0;
}
ssize_t __wrap_read(int fd, void *buf, size_t len)
{
    ++io_calls;
    assert(fd == 600 && len == 8);
    if (token_read < 0) { errno = EACCES; return -1; }
    memcpy(buf, &token, (size_t)token_read); return token_read;
}
ssize_t __wrap___read_chk(int fd, void *buf, size_t len, size_t capacity)
{
    assert(len <= capacity);
    fortified_reads++;
    return __wrap_read(fd, buf, len);
}
ssize_t __wrap_write(int fd, const void *buf, size_t len)
{
    assert(fd == 600 && len == 96); memcpy(&last, buf, len);
    ++io_calls;
    if (write_fail_errno) { errno = write_fail_errno; return -1; }
    if (write_zero_errno) { errno = 0; return -1; }
    if (short_io) { errno = 0; return 12; }
    if (no_complete) {
        mailbox[0] = 0;
        return (ssize_t)len;
    }
    mailbox[0] = forced_done ? forced_done : ((uint64_t)(uint32_t)reply_error << 32) | 1;
    mailbox[1] = 0xfedcba9876543210ULL;
    mailbox[2] = 2; mailbox[3] = 3; mailbox[4] = 4;
    return (ssize_t)len;
}
ssize_t __wrap_pread(int fd, void *buf, size_t len, off_t off)
{ (void)off; ++io_calls; assert(fd == 600); memset(buf, 0, len); errno = 0; return short_io ? 0 : (ssize_t)len; }
/* Some distro compilers redirect the bounded PCI buffer read to this libc
 * entry point. Keep the bound check and route it to the same fake syscall. */
ssize_t __wrap___pread_chk(int fd, void *buf, size_t len, off_t off, size_t capacity)
{
    assert(len <= capacity);
    fortified_reads++;
    return __wrap_pread(fd, buf, len, off);
}
ssize_t __wrap_pwrite(int fd, const void *buf, size_t len, off_t off)
{ (void)buf; (void)off; ++io_calls; assert(fd == 600); errno = 0; return short_io ? 0 : (ssize_t)len; }

static void invalid_inputs(hwio_t *h)
{
    const int widths[] = {-1, 0, 3, 8, 0x7fffffff};
    const unsigned fields[][3] = {
        {32,0,0}, {0,8,0}, {0,0,4096}, {0,0,65535},
        {0,0,1}, {0,0,2}, {0,0,0x101}, {0,0,0x102}, {0,0,0xffe}
    };
    const unsigned before = io_calls;
    uint32_t value = 0xa5a5a5a5;
    uint64_t wide = 0;
    for (size_t i = 0; i < sizeof(widths)/sizeof(widths[0]); ++i) {
        assert(hwio_pci_read(h, 0, 0, 0, 0, widths[i], &value) == -EINVAL);
        assert(hwio_pci_write(h, 0, 0, 0, 0, widths[i], 0) == -EINVAL);
    }
    for (size_t i = 0; i < sizeof(fields)/sizeof(fields[0]); ++i) {
        assert(hwio_pci_read(h, 0, fields[i][0], fields[i][1], fields[i][2], 4, &value) == -EINVAL);
        assert(hwio_pci_write(h, 0, fields[i][0], fields[i][1], fields[i][2], 4, 0) == -EINVAL);
    }
    assert(hwio_pci_read(h, 0, 0, 0, 0xfff, 2, &value) == -EINVAL);
    assert(hwio_pci_write(h, 0, 0, 0, 0xfff, 2, 0) == -EINVAL);
    /* Port I/O 16-bit address-space wraparound rejected before any I/O */
    assert(hwio_io_read(h, 0xffff, 2, &value) == -EINVAL);
    assert(hwio_io_write(h, 0xffff, 2, 0) == -EINVAL);
    assert(hwio_io_read(h, 0xfffd, 4, &value) == -EINVAL);
    assert(hwio_io_write(h, 0xfffd, 4, 0) == -EINVAL);
    assert(hwio_io_read(h, 0xffff, 4, &value) == -EINVAL);
    assert(hwio_io_write(h, 0xffff, 4, 0) == -EINVAL);
    assert(hwio_mem_read(h, UINT64_MAX, 8, &wide) == -EINVAL);
    assert(hwio_mem_write(h, UINT64_MAX, 8, 0) == -EINVAL);
    assert(value == 0xa5a5a5a5 && io_calls == before);
}

static void capability_and_stage_checks(void)
{
    const struct octool_hwio_caps valid = caps_reply;
    struct hwio_diag diag;
    uint64_t value = 0;
    uint32_t pci = 0;
    uint8_t ec = 0;

    /* Stage 1: open() denied (EPERM / EACCES / ENOENT) => HWIO_MOD_OPEN_FAILED */
    {
        const int open_errs[] = { ENOENT, EPERM, EACCES };
        for (size_t i = 0; i < 3; ++i) {
            unsigned c = closes, u = unmaps, m = mappings;
            open_fail_errno = open_errs[i];
            hwio_t *h = hwio_open(NULL);
            assert(h && hwio_get_diag(h, &diag) == 0);
            assert(diag.module_stage == HWIO_MOD_OPEN_FAILED);
            assert(diag.module_error == -open_errs[i]);
            assert(diag.module_features == 0);
            assert(closes == c && unmaps == u && mappings == m);
            hwio_close(h);
        }
        open_fail_errno = 0;
    }

    /* Stage 2: open() ok, GET_CAPS_V1 failed/invalid => HWIO_MOD_CAPS_FAILED before mmap */
    for (unsigned mode = 0; mode < 10; ++mode) {
        unsigned c = closes, u = unmaps, m = mappings;
        caps_reply = valid; query_return = 0;
        switch (mode) {
        case 0: query_return = -1; query_errno = ENOTTY; break;
        case 1: query_return = -1; query_errno = EACCES; break;
        case 2: query_return = 1; break;
        case 3: caps_reply.magic ^= 1; break;
        case 4: caps_reply.version++; break;
        case 5: caps_reply.size--; break;
        case 6: caps_reply.reserved[0] = 1; break;
        case 7: caps_reply.reserved[1] = 1; break;
        case 8: caps_reply.features = 0; break;
        case 9: caps_reply.features = 1ULL << 63; break;
        }
        hwio_t *h = hwio_open(NULL);
        assert(h && hwio_backend_for(h, HWIO_FAM_MMIO) != HWIO_BE_MODULE);
        assert(hwio_get_diag(h, &diag) == 0);
        assert(diag.module_stage == HWIO_MOD_CAPS_FAILED);
        assert(diag.module_error < 0 && diag.module_features == 0);
        assert(closes == c + 1 && unmaps == u && mappings == m);
        hwio_close(h);
    }

    /* Stage 3: open()+caps ok, mmap() fails => HWIO_MOD_MAP_FAILED, fd closed, no munmap */
    {
        unsigned c = closes, u = unmaps;
        caps_reply = valid; query_return = 0;
        mmap_fail_errno = ENOMEM;
        hwio_t *h = hwio_open(NULL);
        assert(h && hwio_get_diag(h, &diag) == 0);
        assert(diag.module_stage == HWIO_MOD_MAP_FAILED && diag.module_error == -ENOMEM);
        assert(diag.module_features == 0);
        assert(closes == c + 1 && unmaps == u);
        hwio_close(h);
        mmap_fail_errno = 0;
    }

    /* Partial capabilities: unknown feature bits ignored, absent families denied */
    caps_reply = valid; query_return = 0;
    caps_reply.features = OCTOOL_CAP_MMIO | (1ULL << 63);
    hwio_t *h = hwio_open(NULL);
    assert(h && hwio_get_diag(h, &diag) == 0 && diag.module_stage == HWIO_MOD_READY);
    assert(hwio_backend_for(h, HWIO_FAM_MMIO) == HWIO_BE_MODULE);
    assert(hwio_backend_for(h, HWIO_FAM_MSR) == HWIO_BE_NONE);
    assert(hwio_backend_for(h, HWIO_FAM_EC) == HWIO_BE_NONE);
    assert(hwio_backend_for(h, HWIO_FAM_CPU) == HWIO_BE_DIRECT);
    unsigned before = io_calls;
    assert(hwio_rdmsr(h, 0, 0, &value) == -EPERM);
    assert(hwio_pci_read(h, 0, 0, 0, 0, 4, &pci) == -EPERM);
    assert(hwio_ec_read(h, 0, &ec) == -EPERM);
    assert(hwio_ec_bank_read(h, 2, 0x0b, &ec) == -EPERM);
    assert(hwio_ec_bank_write(h, 2, 0x0b, 1) == -EPERM && io_calls == before);
    assert(hwio_mem_read(h, 0x8000, 8, &value) == 0 && last.user_id == token);
    hwio_close(h);

    /* Explicit legacy MMIO-only opt-in: skips ioctl, isolates extensions */
    caps_reply = valid; query_return = -1; query_errno = ENOTTY;
    before = queries;
    h = hwio_open_legacy_mmio("/dev/mydev");
    assert(h && queries == before);
    assert(hwio_get_diag(h, &diag) == 0 && diag.module_stage == HWIO_MOD_READY &&
           diag.legacy_mmio_only == 1 && diag.module_features == OCTOOL_CAP_MMIO);
    assert(hwio_backend_for(h, HWIO_FAM_MMIO) == HWIO_BE_MODULE);
    before = io_calls;
    assert(hwio_wrmsr(h, 0, 0, 0) == -EPERM);
    assert(hwio_io_write(h, 0, 4, 0) == -EPERM);
    assert(hwio_pci_write(h, 0, 0, 0, 0, 4, 0) == -EPERM);
    assert(hwio_ec_write(h, 0, 0) == -EPERM);
    assert(hwio_ec_bank_write(h, 1, 0, 0) == -EPERM && io_calls == before);
    assert(hwio_mem_read(h, 0x8000, 8, &value) == 0 && last.cmd == 0x0a && last.user_id == token);
    hwio_close(h);
    query_return = 0;
}

int main(void)
{
    hwio_t *h = hwio_open(NULL);
    struct hwio_diag diag;
    uint64_t value = 0;
    uint32_t words[4], pci = 0;
    uint8_t ec = 0;

    assert(h && hwio_backend_for(h, HWIO_FAM_MSR) == HWIO_BE_MODULE);
    assert(hwio_get_diag(h, &diag) == 0 && diag.module_stage == HWIO_MOD_READY &&
           diag.module_error == 0 && diag.module_features == OCTOOL_CAP_ALL);
    invalid_inputs(h);

    assert(hwio_rdmsr(h, 3, 0x123, &value) == 0 && last.user_id == 3);
    assert(value == 0xfedcba9876543210ULL && last.data0 == 0x123);
    assert(hwio_wrmsr(h, 0, 0x123, value) == 0 && last.user_id == 0);
    assert(hwio_cpuid(h, 5, 1, 2, words) == 0 && last.user_id == 5 && words[3] == 4);
    assert(hwio_rdtsc(h, 7, &value) == 0 && last.user_id == 7);
    assert(hwio_mem_write(h, 0x8000, 8, 0x1122334455667788ULL) == 0);
    assert(last.cmd == 0x0b && last.user_id == token && last.data0 == 0x8000 && last.data1 == 0x1122334455667788ULL);
    assert(hwio_mem_read(h, 0x8000, 8, &value) == 0 && last.cmd == 0x0a && last.user_id == token);

    /* PCIe extended config space (0x100..0xfff) on module transport */
    assert(hwio_pci_read(h, 0x80, 0x15, 2, 0x100, 4, &pci) == 0);
    assert(last.cmd == OCTOOL_OP_PCI_RD && last.user_id == token &&
           last.data0 == 0x80 && last.data1 == 0x15 && last.data2 == 2 &&
           last.data3 == 0x100 && last.data4 == 4);
    assert(hwio_pci_write(h, 0, 31, 7, 0xffc, 4, 0x11223344u) == 0);
    assert(last.cmd == OCTOOL_OP_PCI_WR && last.data3 == 0xffc && last.data4 == 4 && last.data5 == 0x11223344u);
    assert(hwio_pci_read(h, 0, 0, 0, 0xffe, 2, &pci) == 0 && last.data3 == 0xffe && last.data4 == 2);
    assert(hwio_pci_read(h, 0, 0, 0, 0xfff, 1, &pci) == 0 && last.data3 == 0xfff && last.data4 == 1);

    /* Banked EC RAM on module transport */
    assert(hwio_ec_bank_write(h, 2, 0x0b, 0x55) == 0);
    assert(last.cmd == OCTOOL_OP_EC_BANK_WR && last.user_id == token &&
           last.data0 == 0x0b && last.data1 == 2 && last.data2 == 0x55);
    assert(hwio_ec_bank_read(h, 2, 0x0b, &ec) == 0 && ec == 0x10);
    assert(last.cmd == OCTOOL_OP_EC_BANK_RD && last.user_id == token &&
           last.data0 == 0x0b && last.data1 == 2);

    /* Error propagation: rw-fail is distinct from caps-ok/ready! */
    reply_error = -EACCES;
    value = 0xabcdef;
    assert(hwio_rdmsr(h, 3, 0x123, &value) == -EACCES && value == 0xabcdef);
    reply_error = -ETIMEDOUT;
    ec = 0x77;
    assert(hwio_ec_bank_read(h, 2, 0x0b, &ec) == -ETIMEDOUT && ec == 0x77);
    reply_error = -EOPNOTSUPP;
    assert(hwio_ec_bank_write(h, 2, 0x0b, 1) == -EOPNOTSUPP);
    reply_error = -EINVAL;
    assert(hwio_pci_read(h, 0, 0, 0, 0x100, 4, &pci) == -EINVAL);

    /* Malformed completion words rejected as -EPROTO */
    const uint64_t malformed[] = {2, 0x100000001ULL, 0xffffffff00000002ULL, 0xfffff00000000001ULL};
    for (size_t i = 0; i < sizeof(malformed)/sizeof(malformed[0]); ++i) {
        forced_done = malformed[i];
        assert(hwio_mem_read(h, 0x8000, 8, &value) == -EPROTO && value == 0xabcdef);
    }
    forced_done = 0;

    /* Bounded timeout when mailbox completion never arrives */
    reply_error = 0;
    no_complete = 1;
    hwio_set_poll_limit(h, 64);
    value = 0xabcdef;
    assert(hwio_mem_read(h, 0x8000, 8, &value) == -ETIMEDOUT && value == 0xabcdef);
    no_complete = 0;
    hwio_set_poll_limit(h, 0);

    /* Write failure, zero-errno defensive fallback, and short write */
    write_fail_errno = EPERM;
    assert(hwio_wrmsr(h, 3, 0x123, 1) == -EPERM);
    write_fail_errno = 0;
    write_zero_errno = 1;
    assert(hwio_wrmsr(h, 3, 0x123, 1) == -EIO);
    write_zero_errno = 0;
    short_io = 1;
    assert(hwio_wrmsr(h, 3, 0x123, 1) == -EIO);
    short_io = 0;
    hwio_close(h);

    /* Stage 4: Truncated / failed token read => HWIO_MOD_TOKEN_FAILED + unmap + close */
    for (token_read = -1; token_read < 8; ++token_read) {
        unsigned c = closes, u = unmaps;
        h = hwio_open(NULL);
        assert(h && hwio_backend_for(h, HWIO_FAM_MMIO) != HWIO_BE_MODULE);
        assert(hwio_get_diag(h, &diag) == 0 && diag.module_stage == HWIO_MOD_TOKEN_FAILED);
        assert(diag.module_error == (token_read < 0 ? -EACCES : -EIO));
        assert(closes == c + 1 && unmaps == u + 1);
        hwio_close(h);
    }
    token_read = 8;
    short_io = 0;

    capability_and_stage_checks();

    short_io = 1;
    direct_mode = 1;
    h = hwio_open(NULL);
    assert(h && hwio_backend_for(h, HWIO_FAM_MSR) == HWIO_BE_DIRECT);
    assert(hwio_backend_for(h, HWIO_FAM_EC) == HWIO_BE_NONE);
    invalid_inputs(h);
    assert(hwio_rdmsr(h, 3, 0x123, &value) == -EIO);
    assert(hwio_wrmsr(h, 3, 0x123, 1) == -EIO);
    assert(hwio_pci_read(h, 0, 0, 0, 0, 4, &pci) == -EIO);
    assert(hwio_pci_write(h, 0, 0, 0, 0, 4, 1) == -EIO);
    assert(hwio_ec_bank_read(h, 2, 0x0b, &ec) == -EPERM);
    assert(hwio_ec_bank_write(h, 2, 0x0b, 1) == -EPERM);
    /* Sign-bit bogus physical address rejected before opening /dev/mem */
    {
        unsigned before_io = io_calls;
        assert(hwio_mem_read(h, 1ULL << 63, 4, &value) == -EINVAL);
        assert(hwio_mem_write(h, 1ULL << 63, 4, 0) == -EINVAL);
        assert(io_calls == before_io);
    }
    short_io = 0;
    /* Last naturally aligned conventional & PCIe extended config registers remain accepted. */
    assert(hwio_pci_read(h, 255, 31, 7, 252, 4, &pci) == 0);
    assert(hwio_pci_read(h, 0, 0, 0, 0x100, 4, &pci) == 0);
    assert(hwio_pci_write(h, 0, 0, 0, 0xffc, 4, 0x55) == 0);
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);
    assert(page == 4096); /* This test, like the supported targets, is x86-64. */
    for (int width = 2; width <= 8; width *= 2) {
        uint64_t expected = 0x1122334455667788ULL & (UINT64_MAX >> (8 * (8 - width)));
        memory_length = page - 1 + (size_t)width;
        memcpy((char *)mailbox + page - 1, &expected, (size_t)width);
        assert(hwio_mem_read(h, page - 1, width, &value) == 0 && value == expected);
        assert(hwio_mem_write(h, page - 1, width, 0) == 0);
        uint64_t after = 0;
        memcpy(&after, (char *)mailbox + page - 1, (size_t)width);
        assert(after == 0);
    }
    memory_length = 0;
    hwio_close(h);
    puts("PASS: CPU/token/PCIe-ext/banked-EC wire fields, malformed replies, timeout, failed tokens, invalid PCI and MMIO mapping boundaries");
    puts("PASS: separated open/caps/mmap/token/rw stages, capability rejection before mmap, partial capabilities and legacy MMIO-only transport");
    printf("Fortified pread calls intercepted: %u\n", fortified_reads);
    return 0;
}

// SPDX-License-Identifier: GPL-2.0
/* Compile the production bus adapters against API doubles, never hardware.
 * This verifies our validation, PCIe extended config space (cfg_size),
 * mutex-serialized banked EC RAM, bounded EC polling, dispatch and ownership,
 * not the kernel's lock implementation. Actual headers and exported symbols
 * are checked by Kbuild. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
#define PCI_DEVFN(slot, function) (((slot) << 3) | (function))
#define IS_ENABLED(option) OCTOOL_TEST_ACPI

struct mutex { int locked; };
#define DEFINE_MUTEX(name) struct mutex name = { 0 }

struct pci_dev { int refs, locked, cfg_size; };
static struct pci_dev device;
static char events[64];
static unsigned event_count, seen_bus, seen_devfn, seen_offset, seen_width;
static u32 seen_value;
static bool missing, busy;
static int api_status, converted_status;
static unsigned mutex_locks, mutex_unlocks;

static void event(char c)
{
    assert(event_count + 1 < sizeof(events));
    events[event_count++] = c;
    events[event_count] = 0;
}
static inline void mutex_lock(struct mutex *m)
{
    assert(m && !m->locked);
    m->locked = 1;
    mutex_locks++;
    event('M');
}
static inline void mutex_unlock(struct mutex *m)
{
    assert(m && m->locked);
    m->locked = 0;
    mutex_unlocks++;
    event('m');
}
static struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned bus, unsigned devfn)
{
    assert(domain == 0 && device.refs == 0);
    event('G'); seen_bus = bus; seen_devfn = devfn;
    if (missing) return NULL;
    device.refs++;
    return &device;
}
static bool pci_cfg_access_trylock(struct pci_dev *p)
{
    assert(p == &device && p->refs == 1 && !p->locked);
    event('L');
    if (busy) return false;
    p->locked = 1;
    return true;
}
static void pci_cfg_access_unlock(struct pci_dev *p)
{
    assert(p == &device && p->refs == 1 && p->locked);
    event('U'); p->locked = 0;
}
static void pci_dev_put(struct pci_dev *p)
{
    assert(p == &device && p->refs == 1 && !p->locked);
    event('P'); p->refs--;
}
static int pcibios_err_to_errno(int status)
{
    converted_status = status;
    /* The real implementation comes from linux/pci.h. */
    return status == 0x86 ? -ENODEV : status == 0x88 ? -EIO : status;
}
#define CONFIG_API(name, type) \
static int pci_read_config_##name(struct pci_dev *p, int off, type *value) \
{ \
    assert(p == &device && p->refs == 1 && p->locked); \
    assert(off >= 0 && off + (int)sizeof(type) <= p->cfg_size); \
    event('R'); seen_offset = (unsigned)off; seen_width = sizeof(type); \
    *value = (type)0xfedcba98u; return api_status; \
} \
static int pci_write_config_##name(struct pci_dev *p, int off, type value) \
{ \
    assert(p == &device && p->refs == 1 && p->locked); \
    assert(off >= 0 && off + (int)sizeof(type) <= p->cfg_size); \
    event('W'); seen_offset = (unsigned)off; seen_width = sizeof(type); \
    seen_value = value; return api_status; \
}
CONFIG_API(byte, u8)
CONFIG_API(word, u16)
CONFIG_API(dword, u32)

#if OCTOOL_TEST_ACPI
static unsigned ec_calls;
static u8 ec_indices[8], ec_values[8];
static unsigned ec_log_count;
static int ec_status_seq[4];
static unsigned ec_status_pos;
static u8 ec_bank_mem[4][256];
static u8 ec_active_bank;

static int ec_next_status(void)
{
    if (ec_status_pos < 4)
        return ec_status_seq[ec_status_pos++];
    return 0;
}

static int ec_read(u8 index, u8 *value)
{
    int st;
    assert(mutex_locks == mutex_unlocks + 1);
    event('r');
    ec_calls++;
    if (ec_log_count < 8) {
        ec_indices[ec_log_count] = index;
        ec_values[ec_log_count] = 0;
        ec_log_count++;
    }
    st = ec_next_status();
    /* Poison output even on failure: adapter must discard it. */
    *value = st ? 0xa5 : ec_bank_mem[ec_active_bank & 3][index];
    return st;
}

static int ec_write(u8 index, u8 value)
{
    int st;
    assert(mutex_locks == mutex_unlocks + 1);
    event('w');
    ec_calls++;
    if (ec_log_count < 8) {
        ec_indices[ec_log_count] = index;
        ec_values[ec_log_count] = value;
        ec_log_count++;
    }
    st = ec_next_status();
    if (!st) {
        if (index == 0xffU)
            ec_active_bank = value;
        else
            ec_bank_mem[ec_active_bank & 3][index] = value;
    }
    return st;
}
#endif

#include "../kmod/octool_bus_access.h"

static void reset(void)
{
    assert(!device.refs && !device.locked);
#if OCTOOL_TEST_ACPI
    assert(!octool_ec_lock.locked && mutex_locks == mutex_unlocks);
#else
    assert(mutex_locks == 0 && mutex_unlocks == 0);
#endif
    event_count = 0; events[0] = 0;
    missing = busy = false;
    api_status = 0; converted_status = -999;
#if OCTOOL_TEST_ACPI
    ec_log_count = 0;
    ec_status_pos = 0;
    memset(ec_status_seq, 0, sizeof(ec_status_seq));
#endif
}

struct poll_seq {
    const u8 *vals;
    unsigned len;
    unsigned pos;
};

static u8 fake_read_status(void *vctx)
{
    struct poll_seq *s = (struct poll_seq *)vctx;
    if (s->pos < s->len)
        return s->vals[s->pos++];
    return s->len ? s->vals[s->len - 1] : 0xffU;
}

static void test_bounded_ec_poll(void)
{
    const u8 immediate_ibf[] = { 0x00U };
    const u8 delayed_ibf[] = { 0x02U, 0x02U, 0x02U, 0x00U };
    const u8 stuck_ibf[] = { 0x02U };
    const u8 immediate_obf[] = { 0x01U };
    const u8 delayed_obf[] = { 0x00U, 0x00U, 0x01U };
    const u8 stuck_obf[] = { 0x00U };
    const u8 floating_bus[] = { 0xffU };
    struct poll_seq seq;

    assert(octool_ec_wait_ibf_clear(NULL, NULL, 10) == -EINVAL);
    assert(octool_ec_wait_ibf_clear(fake_read_status, &seq, 0) == -EINVAL);
    assert(octool_ec_wait_obf_set(NULL, NULL, 10) == -EINVAL);
    assert(octool_ec_wait_obf_set(fake_read_status, &seq, 0) == -EINVAL);

    seq = (struct poll_seq){ immediate_ibf, 1, 0 };
    assert(octool_ec_wait_ibf_clear(fake_read_status, &seq, 5) == 0 && seq.pos == 1);

    seq = (struct poll_seq){ delayed_ibf, 4, 0 };
    assert(octool_ec_wait_ibf_clear(fake_read_status, &seq, 5) == 0 && seq.pos == 4);

    seq = (struct poll_seq){ delayed_ibf, 4, 0 };
    assert(octool_ec_wait_ibf_clear(fake_read_status, &seq, 3) == -ETIMEDOUT && seq.pos == 3);

    seq = (struct poll_seq){ stuck_ibf, 1, 0 };
    assert(octool_ec_wait_ibf_clear(fake_read_status, &seq, 16) == -ETIMEDOUT);

    seq = (struct poll_seq){ immediate_obf, 1, 0 };
    assert(octool_ec_wait_obf_set(fake_read_status, &seq, 5) == 0 && seq.pos == 1);

    seq = (struct poll_seq){ delayed_obf, 3, 0 };
    assert(octool_ec_wait_obf_set(fake_read_status, &seq, 5) == 0 && seq.pos == 3);

    seq = (struct poll_seq){ stuck_obf, 1, 0 };
    assert(octool_ec_wait_obf_set(fake_read_status, &seq, 16) == -ETIMEDOUT);

    /* Floating bus 0xFF must return -ENODEV immediately (never hang or fake data). */
    seq = (struct poll_seq){ floating_bus, 1, 0 };
    assert(octool_ec_wait_ibf_clear(fake_read_status, &seq, 10) == -ENODEV && seq.pos == 1);
    seq = (struct poll_seq){ floating_bus, 1, 0 };
    assert(octool_ec_wait_obf_set(fake_read_status, &seq, 10) == -ENODEV && seq.pos == 1);
}

int main(void)
{
    const u64 invalid[][5] = {
        {256,0,0,0,4}, {0,32,0,0,4}, {0,0,8,0,4},
        {0,0,0,4096,1}, {0,0,0,4096,4}, {0,0,0,65535,1},
        {0,0,0,1,2}, {0,0,0,2,4}, {0,0,0,0x101,2}, {0,0,0,0x102,4},
        {0,0,0,0xffe,4}, {0,0,0,0xfff,2}, {0,0,0,0xfff,4},
        {0,0,0,0,0}, {0,0,0,0,3}, {0,0,0,0,8},
        {UINT64_MAX,0,0,0,4}, {0,UINT64_MAX,0,0,4}, {0,0,UINT64_MAX,0,4},
        {0,0,0,UINT64_MAX,4}, {0,0,0,0,UINT64_MAX}
    };
    const u64 sentinel = 0xabcdef0123456789ULL;
    u64 result = sentinel;

    device.cfg_size = 256;
    for (unsigned i = 0; i < sizeof(invalid)/sizeof(invalid[0]); ++i) {
        const u64 *f = invalid[i];
        reset();
        assert(octool_pci_access(f[0], f[1], f[2], f[3], f[4], 0, false, &result) == -EINVAL);
        assert(octool_pci_access(f[0], f[1], f[2], f[3], f[4], 0, true, &result) == -EINVAL);
        assert(!event_count && result == sentinel);
    }

    /* Conventional 256-byte PCI device: accepts <= 255, rejects >= 256 after cfg_size check. */
    device.cfg_size = 256;
    for (unsigned width = 1; width <= 4; width *= 2) {
        const unsigned off = 256 - width;
        const u32 mask = width == 4 ? UINT32_MAX : (1u << (width * 8)) - 1;
        reset();
        assert(octool_pci_access(255, 31, 7, off, width, 0, false, &result) == 0);
        assert(!strcmp(events, "GLRUP") && result == (0xfedcba98u & mask));
        assert(seen_bus == 255 && seen_devfn == 255 && seen_offset == off && seen_width == width);
        assert(converted_status == 0);
        reset(); result = sentinel;
        assert(octool_pci_access(255, 31, 7, off, width, sentinel, true, &result) == 0);
        assert(!strcmp(events, "GLWUP") && seen_value == ((u32)sentinel & mask));
        assert(seen_offset == off && seen_width == width && result == sentinel);

        /* Extended offset 0x100 rejected against 256-byte cfg_size before trylock. */
        reset(); result = sentinel;
        assert(octool_pci_access(0, 0, 0, 0x100, width, 0, false, &result) == -EINVAL);
        assert(!strcmp(events, "GP") && result == sentinel);
        reset(); result = sentinel;
        assert(octool_pci_access(0, 0, 0, 0x100, width, 0x12, true, &result) == -EINVAL);
        assert(!strcmp(events, "GP") && result == sentinel);

        for (unsigned writing = 0; writing < 2; ++writing) {
            reset(); missing = true;
            assert(octool_pci_access(0,0,0,0,width,0,writing,&result) == -ENODEV);
            assert(!strcmp(events, "G") && result == sentinel);
            reset(); busy = true;
            assert(octool_pci_access(0,0,0,0,width,0,writing,&result) == -EBUSY);
            assert(!strcmp(events, "GLP") && result == sentinel);
            const int errors[] = {0x86, 0x88, -EACCES};
            const int expected[] = {-ENODEV, -EIO, -EACCES};
            for (unsigned n = 0; n < 3; ++n) {
                reset(); api_status = errors[n];
                assert(octool_pci_access(0,0,0,0,width,0,writing,&result) == expected[n]);
                assert(converted_status == errors[n] && result == sentinel);
                assert(!strcmp(events, writing ? "GLWUP" : "GLRUP"));
            }
        }
    }

    /* Defensive cfg_size <= 0 check. */
    device.cfg_size = 0;
    reset(); result = sentinel;
    assert(octool_pci_access(0, 0, 0, 0, 4, 0, false, &result) == -EINVAL);
    assert(!strcmp(events, "GP") && result == sentinel);

    /* PCIe extended 4096-byte config space (0x100..0xfff). */
    device.cfg_size = 4096;
    for (unsigned width = 1; width <= 4; width *= 2) {
        const unsigned offsets[] = { 0x100u, 0x200u, 4096u - width };
        const u32 mask = width == 4 ? UINT32_MAX : (1u << (width * 8)) - 1;
        for (unsigned k = 0; k < 3; ++k) {
            reset(); result = sentinel;
            assert(octool_pci_access(0x80, 0x15, 2, offsets[k], width, 0, false, &result) == 0);
            assert(!strcmp(events, "GLRUP") && seen_bus == 0x80 && seen_devfn == PCI_DEVFN(0x15, 2));
            assert(seen_offset == offsets[k] && seen_width == width && result == (0xfedcba98u & mask));
            reset(); result = sentinel;
            assert(octool_pci_access(0x80, 0x15, 2, offsets[k], width, sentinel, true, &result) == 0);
            assert(!strcmp(events, "GLWUP") && seen_offset == offsets[k] && seen_width == width);
            assert(seen_value == ((u32)sentinel & mask) && result == sentinel);
        }
    }

    /* Plain & banked EC bounds validation (before mutex or EC calls). */
    reset();
    assert(octool_ec_access(256,0,false,&result) == -EINVAL);
    assert(octool_ec_access(UINT64_MAX,0,false,&result) == -EINVAL);
    assert(octool_ec_access(0,256,true,&result) == -EINVAL);
    assert(octool_ec_access(0,UINT64_MAX,true,&result) == -EINVAL);
    assert(octool_ec_bank_access(256,0,0,false,&result) == -EINVAL);
    assert(octool_ec_bank_access(0,256,0,false,&result) == -EINVAL);
    assert(octool_ec_bank_access(0,0,256,true,&result) == -EINVAL);
    assert(octool_ec_bank_access(0,UINT64_MAX,0,true,&result) == -EINVAL);
    assert(!event_count && result == sentinel);

#if OCTOOL_TEST_ACPI
    assert(ec_calls == 0);
    ec_active_bank = 0;
    ec_bank_mem[0][254] = 0x5a;
    reset();
    assert(octool_ec_access(254,0,false,&result) == 0 && result == 0x5a);
    assert(!strcmp(events, "Mrm") && ec_log_count == 1 && ec_indices[0] == 254);
    reset();
    assert(octool_ec_access(254,0x3c,true,&result) == 0 && ec_bank_mem[0][254] == 0x3c);
    assert(!strcmp(events, "Mwm") && ec_log_count == 1 && ec_indices[0] == 254 && ec_values[0] == 0x3c);
    reset();
    assert(octool_ec_access(255,0x01,true,&result) == 0 && ec_active_bank == 0x01);
    assert(!strcmp(events, "Mwm") && ec_log_count == 1 && ec_indices[0] == 255 && ec_values[0] == 0x01);

    /* Atomic banked EC RAM write + read across two distinct banks under mutex. */
    reset();
    assert(octool_ec_bank_access(0x12, 2, 0x77, true, &result) == 0);
    assert(!strcmp(events, "Mwwm") && ec_log_count == 2);
    assert(ec_indices[0] == 0xff && ec_values[0] == 2);
    assert(ec_indices[1] == 0x12 && ec_values[1] == 0x77);

    reset();
    assert(octool_ec_bank_access(0x12, 3, 0x88, true, &result) == 0);
    assert(!strcmp(events, "Mwwm") && ec_log_count == 2);
    assert(ec_indices[0] == 0xff && ec_values[0] == 3);

    reset(); result = sentinel;
    assert(octool_ec_bank_access(0x12, 2, 0, false, &result) == 0 && result == 0x77);
    assert(!strcmp(events, "Mwrm") && ec_log_count == 2);
    assert(ec_indices[0] == 0xff && ec_values[0] == 2 && ec_indices[1] == 0x12);

    reset(); result = sentinel;
    assert(octool_ec_bank_access(0x12, 3, 0, false, &result) == 0 && result == 0x88);
    assert(!strcmp(events, "Mwrm") && ec_log_count == 2);
    assert(ec_indices[0] == 0xff && ec_values[0] == 3 && ec_indices[1] == 0x12);

    /* Bank-select failure must abort immediately without issuing second EC op. */
    {
        const int bank_errs[] = { -ETIME, -ETIMEDOUT, -ENODEV, -EIO };
        const int bank_exp[]  = { -ETIMEDOUT, -ETIMEDOUT, -ENODEV, -EIO };
        for (unsigned n = 0; n < 4; ++n) {
            reset(); result = sentinel;
            ec_status_seq[0] = bank_errs[n];
            assert(octool_ec_bank_access(0x12, 1, 0, false, &result) == bank_exp[n]);
            assert(!strcmp(events, "Mwm") && ec_log_count == 1 && ec_indices[0] == 0xff);
            assert(result == sentinel);

            reset(); result = sentinel;
            ec_status_seq[0] = 0;
            ec_status_seq[1] = bank_errs[n];
            assert(octool_ec_bank_access(0x12, 1, 0, false, &result) == bank_exp[n]);
            assert(!strcmp(events, "Mwrm") && ec_log_count == 2 && result == sentinel);
        }
    }

    /* Plain EC error propagation including -ETIME -> -ETIMEDOUT normalization. */
    {
        const int errors[] = {-ENODEV, -ETIMEDOUT, -ETIME, -EIO};
        const int expected[] = {-ENODEV, -ETIMEDOUT, -ETIMEDOUT, -EIO};
        for (unsigned n = 0; n < 4; ++n) {
            reset(); result = sentinel; ec_status_seq[0] = errors[n];
            assert(octool_ec_access(0,0,false,&result) == expected[n] && result == sentinel);
            reset(); result = sentinel; ec_status_seq[0] = errors[n];
            assert(octool_ec_access(0,0,true,&result) == expected[n] && result == sentinel);
        }
    }
#else
    assert(octool_ec_access(0,0,false,&result) == -EOPNOTSUPP && result == sentinel);
    assert(octool_ec_access(0,0,true,&result) == -EOPNOTSUPP && result == sentinel);
    assert(octool_ec_bank_access(0,1,0,false,&result) == -EOPNOTSUPP && result == sentinel);
    assert(octool_ec_bank_access(0,1,0x55,true,&result) == -EOPNOTSUPP && result == sentinel);
    assert(!event_count);
#endif

    test_bounded_ec_poll();
#if OCTOOL_TEST_ACPI
    assert(!octool_ec_lock.locked && mutex_locks == mutex_unlocks);
#else
    assert(mutex_locks == 0 && mutex_unlocks == 0);
#endif
    printf("PASS: production PCI/PCIe-ext/EC/banked-EC adapters, mutex, bounded-poll and errors (ACPI=%d)\n", OCTOOL_TEST_ACPI);
    return 0;
}

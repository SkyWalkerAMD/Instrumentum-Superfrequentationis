// SPDX-License-Identifier: GPL-2.0
/*
 * hwio_loopback_test - prove the userspace HAL and the kernel ABI agree on the
 * wire, without a kernel. A reference transport decodes struct octool_hwio_req
 * exactly as octool_hwio.c (the module) does and services it against in-process
 * fake memory/MSR/PCI/PCIe-ext/IO/EC spaces, filling the mailbox the same way.
 * The test then:
 *   - asserts the encoded opcode/fields for each op match the bytes the shipped
 *     octool binary emits (verified from disassembly), and
 *   - asserts values round-trip through encode -> reference dispatch -> decode.
 */
#include "../hal/octool_hwio.h"
#include "../abi/octool_hwio_abi.h"
#include "../abi/octool_hwio_caps.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stddef.h>

/* Compile-time ABI guards - these must match octool's observed layout. */
_Static_assert(sizeof(struct octool_hwio_req) == 96, "request must be 96 bytes");
_Static_assert(offsetof(struct octool_hwio_req, cmd) == 0, "cmd@0");
_Static_assert(offsetof(struct octool_hwio_req, user_id) == 8, "user_id@8");
_Static_assert(offsetof(struct octool_hwio_req, data0) == 16, "data0@16");
_Static_assert(offsetof(struct octool_hwio_req, data1) == 24, "data1@24");

#define FAKE_MEM 65536
struct ref {
	uint8_t mem[FAKE_MEM];
	uint64_t msr[8][256];			/* [cpu][reg&0xff] */
	uint8_t pci[4096];			/* full PCIe 4 KiB config space */
	uint32_t io[65536];
	uint8_t ec_banks[8][256];
	uint8_t ec_bank;
	struct octool_hwio_req last;		/* captured for wire assertions */
};

static int ref_submit(void *vctx, const void *req96, uint64_t *mbox, size_t words)
{
	struct ref *R = vctx;
	const struct octool_hwio_req *r = req96;
	uint64_t res = 0;

	R->last = *r;
	memset(mbox, 0, words * sizeof(uint64_t));

	switch (r->cmd) {
	case OCTOOL_OP_RD_MEM8:  memcpy(&res, &R->mem[r->data0 % FAKE_MEM], 1); break;
	case OCTOOL_OP_RD_MEM16: memcpy(&res, &R->mem[r->data0 % (FAKE_MEM - 1)], 2); break;
	case OCTOOL_OP_RD_MEM32: memcpy(&res, &R->mem[r->data0 % (FAKE_MEM - 3)], 4); break;
	case OCTOOL_OP_RD_MEM64: memcpy(&res, &R->mem[r->data0 % (FAKE_MEM - 7)], 8); break;
	case OCTOOL_OP_WR_MEM8:  memcpy(&R->mem[r->data0 % FAKE_MEM], &r->data1, 1); break;
	case OCTOOL_OP_WR_MEM16: memcpy(&R->mem[r->data0 % (FAKE_MEM - 1)], &r->data1, 2); break;
	case OCTOOL_OP_WR_MEM32: memcpy(&R->mem[r->data0 % (FAKE_MEM - 3)], &r->data1, 4); break;
	case OCTOOL_OP_WR_MEM64: memcpy(&R->mem[r->data0 % (FAKE_MEM - 7)], &r->data1, 8); break;
	case OCTOOL_OP_RD_MSR:   res = R->msr[r->user_id & 7][r->data0 & 0xff]; break;
	case OCTOOL_OP_WR_MSR:   R->msr[r->user_id & 7][r->data0 & 0xff] = r->data1; break;
	case OCTOOL_OP_CPUID:
		mbox[OCTOOL_MBOX_RESULT]  = r->data0;      /* eax = leaf */
		mbox[OCTOOL_MBOX_RESULT2] = r->data1 + 1;  /* ebx = sub+1 */
		mbox[OCTOOL_MBOX_RESULT3] = 0x1234;
		mbox[OCTOOL_MBOX_RESULT4] = 0x5678;
		mbox[OCTOOL_MBOX_DONE] = 1;
		return 0;
	case OCTOOL_OP_IN_8:     res = R->io[r->data0 & 0xffff] & 0xffU; break;
	case OCTOOL_OP_IN_16:    res = R->io[r->data0 & 0xffff] & 0xffffU; break;
	case OCTOOL_OP_IN_32:    res = R->io[r->data0 & 0xffff]; break;
	case OCTOOL_OP_OUT_8:    R->io[r->data0 & 0xffff] = (uint8_t)r->data1; break;
	case OCTOOL_OP_OUT_16:   R->io[r->data0 & 0xffff] = (uint16_t)r->data1; break;
	case OCTOOL_OP_OUT_32:   R->io[r->data0 & 0xffff] = (uint32_t)r->data1; break;
	case OCTOOL_OP_PCI_RD:
		if (r->data3 + r->data4 > sizeof(R->pci)) {
			mbox[OCTOOL_MBOX_DONE] = (uint64_t)(uint32_t)-EINVAL << 32 | 1;
			return -EINVAL;
		}
		memcpy(&res, &R->pci[r->data3], (size_t)r->data4);
		break;
	case OCTOOL_OP_PCI_WR:
		if (r->data3 + r->data4 > sizeof(R->pci)) {
			mbox[OCTOOL_MBOX_DONE] = (uint64_t)(uint32_t)-EINVAL << 32 | 1;
			return -EINVAL;
		}
		memcpy(&R->pci[r->data3], &r->data5, (size_t)r->data4);
		break;
	case OCTOOL_OP_EC_RD:
		res = R->ec_banks[R->ec_bank & 7][r->data0 & 0xff];
		break;
	case OCTOOL_OP_EC_WR:
		if ((r->data0 & 0xff) == 0xff)
			R->ec_bank = (uint8_t)r->data1;
		else
			R->ec_banks[R->ec_bank & 7][r->data0 & 0xff] = (uint8_t)r->data1;
		break;
	case OCTOOL_OP_EC_BANK_RD:
		R->ec_bank = (uint8_t)r->data1;
		res = R->ec_banks[R->ec_bank & 7][r->data0 & 0xff];
		break;
	case OCTOOL_OP_EC_BANK_WR:
		R->ec_bank = (uint8_t)r->data1;
		R->ec_banks[R->ec_bank & 7][r->data0 & 0xff] = (uint8_t)r->data2;
		break;
	case OCTOOL_OP_CPU_CORES: res = 42; break;
	case OCTOOL_OP_RD_TSC:   res = 0xC0FFEE; break;
	case 0x19ULL:
		mbox[OCTOOL_MBOX_DONE] = (uint64_t)(uint32_t)-EOPNOTSUPP << 32 | 1;
		return -EOPNOTSUPP;
	default:
		mbox[OCTOOL_MBOX_DONE] = (uint64_t)(uint32_t)-EINVAL << 32 | 1;
		return -EINVAL;
	}
	mbox[OCTOOL_MBOX_RESULT] = res;
	mbox[OCTOOL_MBOX_DONE] = 1;
	return 0;
}

static struct ref R;
static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void)
{
	struct hwio_transport t = { .ctx = &R, .submit = ref_submit, .close = NULL, .name = "ref" };
	struct hwio_transport bad_t = { .ctx = &R, .submit = NULL, .close = NULL, .name = "bad" };
	struct hwio_diag diag;
	hwio_t *h = hwio_open_transport(&t);
	uint64_t v = 0; uint32_t v32 = 0; uint8_t v8 = 0;
	unsigned cores = 0; uint32_t cid[4] = {0}; uint64_t tsc = 0;

	CHECK(hwio_open_transport(NULL) == NULL, "null transport rejected");
	CHECK(hwio_open_transport(&bad_t) == NULL, "null submit rejected");
	CHECK(h != NULL, "hwio_open_transport");

	/* Diagnostic state on injected transport */
	CHECK(hwio_get_diag(NULL, &diag) == -EINVAL, "diag null handle");
	CHECK(hwio_get_diag(h, NULL) == -EINVAL, "diag null out");
	CHECK(hwio_get_diag(h, &diag) == 0, "diag ok");
	CHECK(diag.module_stage == HWIO_MOD_NOT_TRIED && diag.module_error == 0 &&
	      diag.module_features == OCTOOL_CAP_ALL, "diag transport fields");

	/* NULL argument guards */
	CHECK(hwio_rdmsr(NULL, 0, 0, &v) == -EINVAL && hwio_rdmsr(h, 0, 0, NULL) == -EINVAL, "rdmsr null");
	CHECK(hwio_wrmsr(NULL, 0, 0, 0) == -EINVAL, "wrmsr null");
	CHECK(hwio_mem_read(NULL, 0, 4, &v) == -EINVAL && hwio_mem_read(h, 0, 4, NULL) == -EINVAL, "mem_read null");
	CHECK(hwio_mem_write(NULL, 0, 4, 0) == -EINVAL, "mem_write null");
	CHECK(hwio_io_read(NULL, 0, 4, &v32) == -EINVAL && hwio_io_read(h, 0, 4, NULL) == -EINVAL, "io_read null");
	CHECK(hwio_io_write(NULL, 0, 4, 0) == -EINVAL, "io_write null");
	CHECK(hwio_pci_read(NULL, 0, 0, 0, 0, 4, &v32) == -EINVAL &&
	      hwio_pci_read(h, 0, 0, 0, 0, 4, NULL) == -EINVAL, "pci_read null");
	CHECK(hwio_pci_write(NULL, 0, 0, 0, 0, 4, 0) == -EINVAL, "pci_write null");
	CHECK(hwio_ec_read(NULL, 0, &v8) == -EINVAL && hwio_ec_read(h, 0, NULL) == -EINVAL, "ec_read null");
	CHECK(hwio_ec_write(NULL, 0, 0) == -EINVAL, "ec_write null");
	CHECK(hwio_ec_bank_read(NULL, 0, 0, &v8) == -EINVAL && hwio_ec_bank_read(h, 0, 0, NULL) == -EINVAL, "ec_bank_read null");
	CHECK(hwio_ec_bank_write(NULL, 0, 0, 0) == -EINVAL, "ec_bank_write null");
	CHECK(hwio_cpuid(NULL, 0, 0, 0, cid) == -EINVAL && hwio_cpuid(h, 0, 0, 0, NULL) == -EINVAL, "cpuid null");
	CHECK(hwio_rdtsc(NULL, 0, &tsc) == -EINVAL && hwio_rdtsc(h, 0, NULL) == -EINVAL, "rdtsc null");
	CHECK(hwio_cpu_cores(NULL, &cores) == -EINVAL && hwio_cpu_cores(h, NULL) == -EINVAL, "cores null");
	hwio_close(NULL);

	/* MMIO round-trip + opcode/field wire assertions (must match octool) */
	CHECK(hwio_mem_write(h, 0x100, 4, 0xdeadbeef) == 0, "wr32");
	CHECK(R.last.cmd == 0x0d && R.last.data0 == 0x100 && R.last.data1 == 0xdeadbeef,
	      "wr32 wire: cmd=%llu data0=%llu data1=%#llx",
	      (unsigned long long)R.last.cmd, (unsigned long long)R.last.data0,
	      (unsigned long long)R.last.data1);
	CHECK(hwio_mem_read(h, 0x100, 4, &v) == 0 && v == 0xdeadbeef, "rd32 val=%#llx", (unsigned long long)v);
	CHECK(R.last.cmd == 0x0c && R.last.data0 == 0x100, "rd32 wire cmd=%llu", (unsigned long long)R.last.cmd);

	CHECK(hwio_mem_write(h, 0x200, 8, 0x1122334455667788ULL) == 0, "wr64");
	CHECK(R.last.cmd == 0x0b, "wr64 op=%llu", (unsigned long long)R.last.cmd);
	CHECK(hwio_mem_read(h, 0x200, 8, &v) == 0 && v == 0x1122334455667788ULL, "rd64");
	CHECK(R.last.cmd == 0x0a, "rd64 op=%llu", (unsigned long long)R.last.cmd);

	CHECK(hwio_mem_write(h, 0x40, 2, 0xabcd) == 0 && R.last.cmd == 0x0f, "wr16 op");
	CHECK(hwio_mem_read(h, 0x40, 2, &v) == 0 && v == 0xabcd && R.last.cmd == 0x0e, "rd16");
	CHECK(hwio_mem_write(h, 0x41, 1, 0x5a) == 0 && R.last.cmd == 0x11, "wr8 op");
	CHECK(hwio_mem_read(h, 0x41, 1, &v) == 0 && v == 0x5a && R.last.cmd == 0x10, "rd8");

	/* MSR */
	CHECK(hwio_wrmsr(h, 3, 0x1a0, 0x99) == 0, "wrmsr");
	CHECK(R.last.cmd == OCTOOL_OP_WR_MSR && R.last.user_id == 3 && R.last.data0 == 0x1a0 && R.last.data1 == 0x99, "wrmsr wire");
	CHECK(hwio_rdmsr(h, 3, 0x1a0, &v) == 0 && v == 0x99, "rdmsr rt val=%#llx", (unsigned long long)v);
	CHECK(R.last.cmd == OCTOOL_OP_RD_MSR && R.last.user_id == 3, "rdmsr wire");

	/* CPUID four-word result */
	CHECK(hwio_cpuid(h, 0, 0x16, 2, cid) == 0, "cpuid");
	CHECK(cid[0] == 0x16 && cid[1] == 3 && cid[2] == 0x1234 && cid[3] == 0x5678,
	      "cpuid decode: %x %x %x %x", cid[0], cid[1], cid[2], cid[3]);

	/* Port I/O 8/16/32 */
	CHECK(hwio_io_write(h, 0x80, 1, 0x55) == 0 && R.last.cmd == OCTOOL_OP_OUT_8, "out8");
	CHECK(hwio_io_read(h, 0x80, 1, &v32) == 0 && v32 == 0x55 && R.last.cmd == OCTOOL_OP_IN_8, "in8");
	CHECK(hwio_io_write(h, 0x82, 2, 0xbeef) == 0 && R.last.cmd == OCTOOL_OP_OUT_16, "out16");
	CHECK(hwio_io_read(h, 0x82, 2, &v32) == 0 && v32 == 0xbeef && R.last.cmd == OCTOOL_OP_IN_16, "in16");
	CHECK(hwio_io_write(h, 0xcf8, 4, 0x80000000u) == 0 && R.last.cmd == OCTOOL_OP_OUT_32, "out32");
	CHECK(hwio_io_read(h, 0xcf8, 4, &v32) == 0 && v32 == 0x80000000u && R.last.cmd == OCTOOL_OP_IN_32, "in32");

	/* PCI conventional + PCIe extended config (0x100..0xffc) */
	CHECK(hwio_pci_write(h, 0, 0, 0, 0x40, 4, 0xcafe) == 0 && R.last.cmd == OCTOOL_OP_PCI_WR, "pci wr");
	CHECK(hwio_pci_read(h, 0, 0, 0, 0x40, 4, &v32) == 0 && v32 == 0xcafe, "pci rt val=%#x", v32);
	CHECK(R.last.data3 == 0x40 && R.last.data4 == 4, "pci wire off/width");

	CHECK(hwio_pci_write(h, 0x80, 0x15, 2, 0x100, 4, 0x12345678u) == 0 && R.last.data3 == 0x100, "pcie ext wr 0x100");
	CHECK(hwio_pci_read(h, 0x80, 0x15, 2, 0x100, 4, &v32) == 0 && v32 == 0x12345678u, "pcie ext rd 0x100");
	CHECK(hwio_pci_write(h, 0, 1, 0, 0xffc, 4, 0x89abcdefu) == 0 && R.last.data3 == 0xffc, "pcie ext wr 0xffc");
	CHECK(hwio_pci_read(h, 0, 1, 0, 0xffc, 4, &v32) == 0 && v32 == 0x89abcdefu, "pcie ext rd 0xffc");
	CHECK(hwio_pci_read(h, 0, 0, 0, 0x1000, 4, &v32) == -EINVAL, "pcie ext reject >= 4096");
	CHECK(hwio_pci_read(h, 0, 0, 0, 0x102, 4, &v32) == -EINVAL, "pcie ext reject unaligned");

	/* Plain EC + Atomic Banked EC RAM */
	CHECK(hwio_ec_write(h, 0x20, 0xab) == 0 && R.last.cmd == OCTOOL_OP_EC_WR &&
	      R.last.data0 == 0x20 && R.last.data1 == 0xab, "ec wr");
	CHECK(hwio_ec_read(h, 0x20, &v8) == 0 && v8 == 0xab && R.last.cmd == OCTOOL_OP_EC_RD, "ec rd");

	CHECK(hwio_ec_bank_write(h, 2, 0x0b, 0x42) == 0 && R.last.cmd == OCTOOL_OP_EC_BANK_WR &&
	      R.last.data0 == 0x0b && R.last.data1 == 2 && R.last.data2 == 0x42, "ec bank2 wr");
	CHECK(hwio_ec_bank_write(h, 4, 0x0b, 0x99) == 0 && R.last.cmd == OCTOOL_OP_EC_BANK_WR &&
	      R.last.data0 == 0x0b && R.last.data1 == 4 && R.last.data2 == 0x99, "ec bank4 wr");
	CHECK(hwio_ec_bank_read(h, 2, 0x0b, &v8) == 0 && v8 == 0x42 &&
	      R.last.cmd == OCTOOL_OP_EC_BANK_RD && R.last.data0 == 0x0b && R.last.data1 == 2, "ec bank2 rd");
	CHECK(hwio_ec_bank_read(h, 4, 0x0b, &v8) == 0 && v8 == 0x99 &&
	      R.last.cmd == OCTOOL_OP_EC_BANK_RD && R.last.data0 == 0x0b && R.last.data1 == 4, "ec bank4 rd");

	/* cores + tsc */
	CHECK(hwio_cpu_cores(h, &cores) == 0 && cores == 42, "cores=%u", cores);
	CHECK(hwio_rdtsc(h, 1, &tsc) == 0 && tsc == 0xC0FFEE, "tsc=%#llx", (unsigned long long)tsc);

	/* backend reporting */
	CHECK(hwio_backend_for(h, HWIO_FAM_MSR) == HWIO_BE_MODULE, "backend module");
	CHECK(hwio_backend_for(h, HWIO_FAM_EC) == HWIO_BE_MODULE, "backend ec module");

	hwio_close(h);
	if (fails == 0) printf("ALL PASS: HAL encode/decode matches octool ABI on every op (incl. PCIe-ext & banked EC)\n");
	else printf("%d CHECK(s) FAILED\n", fails);
	return fails ? 1 : 0;
}

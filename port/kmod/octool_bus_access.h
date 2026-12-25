/* SPDX-License-Identifier: GPL-2.0 */
/* Internal bus adapters. Include after linux/pci.h, linux/acpi.h, and
 * linux/mutex.h. The offline test supplies API doubles and exercises these
 * same functions. */
#ifndef OCTOOL_BUS_ACCESS_H
#define OCTOOL_BUS_ACCESS_H

#define OCTOOL_PCI_CFG_SPACE_SIZE     256U
#define OCTOOL_PCI_CFG_SPACE_EXP_SIZE 4096U
#define OCTOOL_EC_BANK_REG            0xffU
#define OCTOOL_EC_STATUS_OBF          0x01U
#define OCTOOL_EC_STATUS_IBF          0x02U

#if IS_ENABLED(CONFIG_ACPI)
/* Serialize all module-initiated ACPI EC operations so a banked EC RAM
 * sequence (write bank selector reg 0xFF + target reg read/write) cannot be
 * interleaved by another concurrent handle inside this module. */
static DEFINE_MUTEX(octool_ec_lock);
#endif

static inline int octool_ec_normalize_errno(int rc)
{
#ifdef ETIME
	if (rc == -ETIME)
		return -ETIMEDOUT;
#endif
	return rc;
}

/*
 * Bounded EC status polling helper (clean-room contract replacing legacy
 * wait_ec_free/wait_obf inline-asm infinite busy-waits):
 *  - Rejects floating bus (0xFF) with -ENODEV instead of hanging or returning
 *    0xFF as fake valid data.
 *  - Enforces a strict iteration budget and returns -ETIMEDOUT on expiry.
 *  - Never touches raw fixed I/O ports 0x62/0x66 directly.
 */
static inline int octool_ec_poll_status(u8 (*read_status)(void *ctx),
					void *ctx, u8 mask, u8 expected,
					unsigned int max_polls)
{
	unsigned int i;

	if (!read_status || max_polls == 0)
		return -EINVAL;
	for (i = 0; i < max_polls; i++) {
		u8 status = read_status(ctx);

		if (status == 0xffU)
			return -ENODEV;
		if ((status & mask) == expected)
			return 0;
	}
	return -ETIMEDOUT;
}

static inline int octool_ec_wait_ibf_clear(u8 (*read_status)(void *ctx),
					   void *ctx, unsigned int max_polls)
{
	return octool_ec_poll_status(read_status, ctx, OCTOOL_EC_STATUS_IBF,
				     0x00U, max_polls);
}

static inline int octool_ec_wait_obf_set(u8 (*read_status)(void *ctx),
					 void *ctx, unsigned int max_polls)
{
	return octool_ec_poll_status(read_status, ctx, OCTOOL_EC_STATUS_OBF,
				     OCTOOL_EC_STATUS_OBF, max_polls);
}

static int octool_pci_access(u64 bus, u64 dev, u64 fn, u64 off, u64 width,
			     u64 value, bool writing, u64 *result)
{
	struct pci_dev *pdev;
	u8 byte = 0;
	u16 word = 0;
	u32 dword = 0;
	int rc;

	/* Validate before narrowing any field of the 96-byte request. Supports
	 * conventional (0x00..0xff) and PCIe extended (0x100..0xfff) config
	 * space through the PCI core (ACPI MCFG/ECAM), never raw unlocked
	 * 0xcf8/0xcfc or buggy decimal/0xdfffffff address arithmetic. */
	if (bus > 255 || dev > 31 || fn > 7 ||
	    (width != 1 && width != 2 && width != 4) ||
	    off >= OCTOOL_PCI_CFG_SPACE_EXP_SIZE ||
	    off + width > OCTOOL_PCI_CFG_SPACE_EXP_SIZE ||
	    (off & (width - 1)))
		return -EINVAL;
	pdev = pci_get_domain_bus_and_slot(0, (unsigned int)bus,
					 PCI_DEVFN(dev, fn));
	if (!pdev)
		return -ENODEV;
	/* Enforce the device's actual enumerated config-space size (256 B for
	 * conventional PCI, 4096 B for PCIe extended config space). */
	if (pdev->cfg_size <= 0 || off + width > (u64)pdev->cfg_size) {
		pci_dev_put(pdev);
		return -EINVAL;
	}
	/* Respect config blockers (e.g. reset), without waiting indefinitely for
	 * them. The public accessors below use the platform's config mechanism
	 * and its locks; a module-local CF8/CFC lock cannot provide this. */
	if (!pci_cfg_access_trylock(pdev)) {
		pci_dev_put(pdev);
		return -EBUSY;
	}
	if (writing) {
		switch (width) {
		case 1: rc = pci_write_config_byte(pdev, (int)off, (u8)value); break;
		case 2: rc = pci_write_config_word(pdev, (int)off, (u16)value); break;
		default: rc = pci_write_config_dword(pdev, (int)off, (u32)value); break;
		}
	} else {
		switch (width) {
		case 1: rc = pci_read_config_byte(pdev, (int)off, &byte); dword = byte; break;
		case 2: rc = pci_read_config_word(pdev, (int)off, &word); dword = word; break;
		default: rc = pci_read_config_dword(pdev, (int)off, &dword); break;
		}
	}
	rc = pcibios_err_to_errno(rc);
	pci_cfg_access_unlock(pdev);
	pci_dev_put(pdev);
	if (!rc && !writing)
		*result = dword;
	return rc;
}

static int octool_ec_access(u64 index, u64 value, bool writing, u64 *result)
{
	if (index > 255 || (writing && value > 255))
		return -EINVAL;
#if IS_ENABLED(CONFIG_ACPI)
	{
		u8 byte = 0;
		int rc;

		/* These APIs address the ACPI driver's first EC, with its
		 * bounded IBF/OBF waits, transaction mutex and firmware global
		 * lock where required. No fixed-port fallback and no inference
		 * about a board's registers or their units. */
		mutex_lock(&octool_ec_lock);
		if (writing)
			rc = ec_write((u8)index, (u8)value);
		else
			rc = ec_read((u8)index, &byte);
		mutex_unlock(&octool_ec_lock);
		rc = octool_ec_normalize_errno(rc);
		if (!rc && !writing)
			*result = byte;
		return rc;
	}
#else
	(void)result;
	return -EOPNOTSUPP;
#endif
}

static int octool_ec_bank_access(u64 index, u64 bank, u64 value, bool writing,
				 u64 *result)
{
	if (index > 255 || bank > 255 || (writing && value > 255))
		return -EINVAL;
#if IS_ENABLED(CONFIG_ACPI)
	{
		u8 byte = 0;
		int rc;

		/* Atomically select the EC RAM bank via register 0xFF and then
		 * access the target register under octool_ec_lock. Abort
		 * immediately if bank selection fails so the second access
		 * never lands on the wrong bank. */
		mutex_lock(&octool_ec_lock);
		rc = ec_write((u8)OCTOOL_EC_BANK_REG, (u8)bank);
		if (!rc) {
			if (writing)
				rc = ec_write((u8)index, (u8)value);
			else
				rc = ec_read((u8)index, &byte);
		}
		mutex_unlock(&octool_ec_lock);
		rc = octool_ec_normalize_errno(rc);
		if (!rc && !writing)
			*result = byte;
		return rc;
	}
#else
	(void)result;
	return -EOPNOTSUPP;
#endif
}

#endif

// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 *
 * iegd WOPCM (Write Once Protected Content Memory) initialization.
 *
 * Single-tile, GT0-only, no-HuC configuration.
 *
 * WOPCM layout (iGPU, 2MB total):
 *
 *   +====================+  <-- WOPCM top (2MB)
 *   |  HW contexts RSVD  |  36KB  (WOPCM_HW_CTX_RESERVED)
 *   +====================+  <-- GuC WOPCM top
 *   |                    |
 *   |   GuC WOPCM        |  ~1984KB
 *   |                    |
 *   +====================+  <-- guc.base = 16KB (aligned WOPCM_RESERVED_SIZE)
 *   |   WOPCM RSVD       |  16KB
 *   +====================+  <-- WOPCM base (offset 0)
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "wopcm.h"
#include "regs/cmn_guc_regs.h"

#define IEGD_WOPCM_SIZE SZ_2M
#define IEGD_MAX_WOPCM_SIZE SZ_8M
#define WOPCM_RESERVED_SIZE SZ_16K
#define GUC_WOPCM_RESERVED SZ_16K
#define GUC_WOPCM_STACK_RESERVED SZ_8K
#define GUC_WOPCM_OFFSET_ALIGNMENT (1UL << GUC_WOPCM_OFFSET_SHIFT)
#define WOPCM_HW_CTX_RESERVED (SZ_32K + SZ_4K)

/**
 * __check_layout - validate WOPCM partition layout
 * @wopcm_size: total WOPCM size in bytes
 * @guc_wopcm_base: GuC region base offset
 * @guc_wopcm_size: GuC region size
 * @guc_fw_size: GuC firmware size in bytes
 *
 * Checks that the GuC region fits within usable WOPCM and is large
 * enough to hold the firmware plus reserved areas.
 *
 * Return: true if layout is valid, false otherwise.
 */
static bool __check_layout(u32 wopcm_size, u32 guc_wopcm_base, u32 guc_wopcm_size, u32 guc_fw_size)
{
	const u32 ctx_rsvd = WOPCM_HW_CTX_RESERVED;
	u32 size = 0;

	size = wopcm_size - ctx_rsvd;
	if (unlikely(guc_wopcm_base >= size || guc_wopcm_size > size - guc_wopcm_base)) {
		ERR("WOPCM: invalid GuC region: base=%uK + size=%uK > usable=%uK\n", guc_wopcm_base / SZ_1K,
			guc_wopcm_size / SZ_1K, size / SZ_1K);
		return false;
	}

	size = guc_fw_size + GUC_WOPCM_RESERVED + GUC_WOPCM_STACK_RESERVED;
	if (unlikely(guc_wopcm_size < size)) {
		ERR("WOPCM: no space for GuC FW: guc_wopcm_size=%uK < required=%uK\n", guc_wopcm_size / SZ_1K, size / SZ_1K);
		return false;
	}

	return true;
}

/**
 * __wopcm_regs_locked - check if GT0 WOPCM registers are already committed
 * @dev: the iegd device
 * @guc_wopcm_base: output for committed GuC WOPCM base offset
 * @guc_wopcm_size: output for committed GuC WOPCM size
 *
 * Return: true if registers are locked, false otherwise.
 */
static bool __wopcm_regs_locked(struct iegd_device *dev, u32 *guc_wopcm_base, u32 *guc_wopcm_size)
{
	u32 reg_base = mmio_read32(dev->mmio_base, DMA_GUC_WOPCM_OFFSET);
	u32 reg_size = mmio_read32(dev->mmio_base, GUC_WOPCM_SIZE);

	if (!(reg_size & GUC_WOPCM_SIZE_LOCKED) || !(reg_base & GUC_WOPCM_OFFSET_VALID)) {
		return false;
	}

	*guc_wopcm_base = reg_base & GUC_WOPCM_OFFSET_MASK;
	*guc_wopcm_size = reg_size & GUC_WOPCM_SIZE_MASK;
	return true;
}

/**
 * __wopcm_init_regs - write and verify WOPCM layout registers
 * @dev: the iegd device
 * @wopcm: WOPCM layout to program
 *
 * GUC_WOPCM_SIZE is written first (with LOCKED bit), then
 * DMA_GUC_WOPCM_OFFSET (with VALID bit). Both are write-once.
 *
 * Return: 0 on success, -EIO if readback verification fails.
 */
static int __wopcm_init_regs(struct iegd_device *dev, struct iegd_wopcm *wopcm)
{
	u32 base = wopcm->guc.base;
	u32 size = wopcm->guc.size;
	u32 size_val = (size & GUC_WOPCM_SIZE_MASK) | GUC_WOPCM_SIZE_LOCKED;
	u32 offset_val = (base & GUC_WOPCM_OFFSET_MASK) | GUC_WOPCM_OFFSET_VALID;
	u32 rb = 0;

	OAL_WARN_ON(!(base & GUC_WOPCM_OFFSET_MASK));
	OAL_WARN_ON(base & ~GUC_WOPCM_OFFSET_MASK);
	OAL_WARN_ON(!(size & GUC_WOPCM_SIZE_MASK));
	OAL_WARN_ON(size & ~GUC_WOPCM_SIZE_MASK);

	mmio_write32(dev->mmio_base, GUC_WOPCM_SIZE, size_val);
	rb = mmio_read32(dev->mmio_base, GUC_WOPCM_SIZE);
	if ((rb & (GUC_WOPCM_SIZE_MASK | GUC_WOPCM_SIZE_LOCKED)) != size_val) {
		ERR("WOPCM: GUC_WOPCM_SIZE verify failed: wrote 0x%08x read 0x%08x\n", size_val, rb);
		goto err;
	}

	mmio_write32(dev->mmio_base, DMA_GUC_WOPCM_OFFSET, offset_val);
	rb = mmio_read32(dev->mmio_base, DMA_GUC_WOPCM_OFFSET);
	if ((rb & (GUC_WOPCM_OFFSET_MASK | GUC_WOPCM_OFFSET_VALID)) != offset_val) {
		ERR("WOPCM: DMA_GUC_WOPCM_OFFSET verify failed: wrote 0x%08x read 0x%08x\n", offset_val, rb);
		goto err;
	}

	return 0;

err:
	ERR("WOPCM: register init failed\n");
	ERR("WOPCM: GUC_WOPCM_SIZE(0x%x)       = 0x%08x\n", GUC_WOPCM_SIZE.addr,
		mmio_read32(dev->mmio_base, GUC_WOPCM_SIZE));
	ERR("WOPCM: DMA_GUC_WOPCM_OFFSET(0x%x) = 0x%08x\n", DMA_GUC_WOPCM_OFFSET.addr,
		mmio_read32(dev->mmio_base, DMA_GUC_WOPCM_OFFSET));
	return -EIO;
}

/**
 * iegd_wopcm_init - partition WOPCM and program GT0 layout registers
 * @dev: the iegd device
 * @guc_fw_size: GuC firmware size in bytes (used to validate the layout)
 *
 * Must be called with force-wake held on GT0.
 *
 * Return: 0 on success, negative errno on failure.
 */
int iegd_wopcm_init(struct iegd_device *dev, u32 guc_fw_size)
{
	struct iegd_wopcm *wopcm = &dev->wopcm;
	u32 ctx_rsvd = WOPCM_HW_CTX_RESERVED;
	u32 guc_wopcm_base = 0;
	u32 guc_wopcm_size = 0;
	bool locked = false;
	int ret = 0;

	if (!guc_fw_size) {
		ERR("WOPCM: GuC firmware size is 0 - cannot partition WOPCM\n");
		return -EINVAL;
	}

	wopcm->size = IEGD_WOPCM_SIZE;
	INFO("WOPCM: total=%uKB, guc_fw_size=%uKB\n", wopcm->size / SZ_1K, guc_fw_size / SZ_1K);

	OAL_WARN_ON(guc_fw_size >= wopcm->size);
	OAL_WARN_ON(ctx_rsvd + WOPCM_RESERVED_SIZE >= wopcm->size);

	locked = __wopcm_regs_locked(dev, &guc_wopcm_base, &guc_wopcm_size);
	if (locked) {
		INFO("WOPCM: registers already locked - guc_base=0x%x guc_size=%uKB\n", guc_wopcm_base, guc_wopcm_size / SZ_1K);
		wopcm->size = IEGD_MAX_WOPCM_SIZE;
		goto check;
	}

	guc_wopcm_base = ALIGN(WOPCM_RESERVED_SIZE, GUC_WOPCM_OFFSET_ALIGNMENT);
	guc_wopcm_base = min(guc_wopcm_base, wopcm->size - ctx_rsvd);

	guc_wopcm_size = (wopcm->size - ctx_rsvd - guc_wopcm_base) & GUC_WOPCM_SIZE_MASK;

	INFO("WOPCM: calculated guc_base=0x%x (%uKB) guc_size=%uKB\n", guc_wopcm_base, guc_wopcm_base / SZ_1K,
		 guc_wopcm_size / SZ_1K);

check:
	if (!__check_layout(wopcm->size, guc_wopcm_base, guc_wopcm_size, guc_fw_size)) {
		ERR("WOPCM: layout validation failed\n");
		return -E2BIG;
	}

	OAL_WARN_ON(!guc_wopcm_base);
	OAL_WARN_ON(!guc_wopcm_size);

	wopcm->guc.base = guc_wopcm_base;
	wopcm->guc.size = guc_wopcm_size;

	if (!locked) {
		ret = __wopcm_init_regs(dev, wopcm);
	}

	if (!ret) {
		INFO("WOPCM: OK - guc_base=0x%x guc_size=%uKB\n", wopcm->guc.base, wopcm->guc.size / SZ_1K);
		INFO("WOPCM: GUC_WOPCM_SIZE=0x%08x DMA_GUC_WOPCM_OFFSET=0x%08x\n", mmio_read32(dev->mmio_base, GUC_WOPCM_SIZE),
			 mmio_read32(dev->mmio_base, DMA_GUC_WOPCM_OFFSET));
	}

	return ret;
}

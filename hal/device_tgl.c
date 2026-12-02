/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "device_platform.h"
#include "regs/cmn_gt_regs.h"

const u32 gen12_pat_table[GEN12_PAT_TABLE_SIZE] = {
	GEN12_PAT_WB, GEN12_PAT_WC, GEN12_PAT_WT, GEN12_PAT_UC, GEN12_PAT_WB, GEN12_PAT_WB, GEN12_PAT_WB, GEN12_PAT_WB,
};

static const enum xe_gt_type tgl_cache_gt_types[] = {
	XE_GT_TYPE_MAIN,
};

/**
 * device_tgl_force_wake_get - Acquire a reference to the awake TGL main GT
 * @iegd_dev: Device owning the forcewake domain
 * @gt_type: GT domain; only XE_GT_TYPE_MAIN is supported
 *
 * Return: 0 on success, -EINVAL for another GT, or -ETIMEDOUT on ACK failure.
 */
static int device_tgl_force_wake_get(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	oal_ktime_t deadline = 0;
	u32 ack = 0;

	if (gt_type != XE_GT_TYPE_MAIN) {
		return -EINVAL;
	}

	oal_mutex_lock(&iegd_dev->fw_lock);

	if (iegd_dev->fw_refcount[gt_type]++ > 0) {
		oal_mutex_unlock(&iegd_dev->fw_lock);
		return 0;
	}

	deadline = oal_ktime_add_ms(oal_ktime_get(), 50);

	mmio_write32(iegd_dev->mmio_base, FORCEWAKE_GT, XE_FW_GT_MASK | XE_FW_GT);
	(void)mmio_read32(iegd_dev->mmio_base, GEN12_FORCEWAKE_ACK);

	do {
		ack = mmio_read32(iegd_dev->mmio_base, GEN12_FORCEWAKE_ACK);
		if (ack & GEN12_FORCEWAKE_ACK_BIT) {
			oal_mutex_unlock(&iegd_dev->fw_lock);
			return 0;
		}
		oal_udelay(10);
	} while (oal_ktime_before(oal_ktime_get(), deadline));

	oal_err("iegd: TGL force_wake_get GT ACK timeout (GEN12_FORCEWAKE_ACK=0x%08x)\n", ack);
	mmio_write32(iegd_dev->mmio_base, FORCEWAKE_GT, XE_FW_GT_MASK);
	(void)mmio_read32(iegd_dev->mmio_base, GEN12_FORCEWAKE_ACK);
	--iegd_dev->fw_refcount[gt_type];

	oal_mutex_unlock(&iegd_dev->fw_lock);
	return -ETIMEDOUT;
}

/**
 * device_tgl_force_wake_put - Release a TGL main GT forcewake reference
 * @iegd_dev: Device owning the forcewake domain
 * @gt_type: GT domain; non-main domains are ignored
 *
 * Clears the hardware request when the last reference is released.
 */
static void device_tgl_force_wake_put(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	if (gt_type != XE_GT_TYPE_MAIN) {
		return;
	}

	oal_mutex_lock(&iegd_dev->fw_lock);

	if (iegd_dev->fw_refcount[gt_type] == 0) {
		oal_mutex_unlock(&iegd_dev->fw_lock);
		oal_warn("iegd: force_wake_put with no grip held on GT %d\n", gt_type);
		return;
	}

	if (--iegd_dev->fw_refcount[gt_type] == 0) {
		mmio_write32(iegd_dev->mmio_base, FORCEWAKE_GT, XE_FW_GT_MASK);
		(void)mmio_read32(iegd_dev->mmio_base, GEN12_FORCEWAKE_ACK);
	}

	oal_mutex_unlock(&iegd_dev->fw_lock);
}

/**
 * device_tgl_pat_init - Program the Gen12 PAT entries on the main GT
 * @iegd_dev: Device whose PAT registers are programmed
 * @gt_type: GT domain held awake by the caller; non-main domains are ignored
 */
static void device_tgl_pat_init(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	if (gt_type != XE_GT_TYPE_MAIN) {
		return;
	}

	for (u32 i = 0; i < ARRAY_SIZE(gen12_pat_table); i++) {
		mmio_write32(iegd_dev->mmio_base, GEN12_PAT_INDEX(i), gen12_pat_table[i]);
	}
}

/**
 * device_tgl_flat_ccs_probe - Mark flat CCS as unsupported on TGL
 * @iegd_dev: Device whose has_flat_ccs flag is cleared
 */
static void device_tgl_flat_ccs_probe(struct iegd_device *iegd_dev) { iegd_dev->has_flat_ccs = false; }

const struct iegd_device_platform_ops iegd_device_tgl_ops = {
	.force_wake_get = device_tgl_force_wake_get,
	.force_wake_put = device_tgl_force_wake_put,
	.pat_init = device_tgl_pat_init,
	.flat_ccs_probe = device_tgl_flat_ccs_probe,
	.cache_gt_types = tgl_cache_gt_types,
	.cache_gt_count = ARRAY_SIZE(tgl_cache_gt_types),
	.has_mocs = true,
	/* render_enabled (= IEGD_ENABLE_RENDER && !display_only) gates both GuC
	 * init and GuC G2H IRQ dispatch together, so GuC-only bring-up can't be
	 * split from render submission without deeper surgery. Requires TGL
	 * PPGTT 4-level PML4 + Gen12 MOCS fixes to be present; without them,
	 * real batch submission causes a GuC CAT error and the queue is banned. */
	.display_only = false,
};

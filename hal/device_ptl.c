/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "device_platform.h"
#include "regs/cmn_gt_regs.h"

static const struct xe_pat_table_entry xe2_pat_table[] = {
	[0] = XE2_PAT(0, 0, 0, 0, 3, 0),
	[1] = XE2_PAT(0, 0, 0, 0, 3, 2),
	[2] = XE2_PAT(0, 0, 0, 0, 3, 3),
	[3] = XE2_PAT(0, 0, 0, 3, 3, 0),
	[4] = XE2_PAT(0, 0, 0, 3, 0, 2),
	[5] = XE2_PAT(0, 0, 0, 3, 3, 2),
	[6] = XE2_PAT(1, 0, 0, 1, 3, 0),
	[7] = XE2_PAT(0, 0, 0, 3, 0, 3),
	[8] = XE2_PAT(0, 0, 0, 3, 0, 0),
	[9] = XE2_PAT(0, 1, 0, 0, 3, 0),
	[10] = XE2_PAT(0, 1, 0, 3, 0, 0),
	[11] = XE2_PAT(1, 1, 0, 1, 3, 0),
	[12] = XE2_PAT(0, 1, 0, 3, 3, 0),
	[13] = XE2_PAT(0, 0, 0, 0, 0, 0),
	[14] = XE2_PAT(0, 1, 0, 0, 0, 0),
	[15] = XE2_PAT(1, 1, 0, 1, 1, 0),
	/* 16..19 are reserved; leave set to all 0's */
	[20] = XE2_PAT(0, 0, 1, 0, 3, 0),
	[21] = XE2_PAT(0, 1, 1, 0, 3, 0),
	[22] = XE2_PAT(0, 0, 1, 0, 3, 2),
	[23] = XE2_PAT(0, 0, 1, 0, 3, 3),
	[24] = XE2_PAT(0, 0, 2, 0, 3, 0),
	[25] = XE2_PAT(0, 1, 2, 0, 3, 0),
	[26] = XE2_PAT(0, 0, 2, 0, 3, 2),
	[27] = XE2_PAT(0, 0, 2, 0, 3, 3),
	[28] = XE2_PAT(0, 0, 3, 0, 3, 0),
	[29] = XE2_PAT(0, 1, 3, 0, 3, 0),
	[30] = XE2_PAT(0, 0, 3, 0, 3, 2),
	[31] = XE2_PAT(0, 0, 3, 0, 3, 3),
};

static const struct xe_pat_table_entry xe2_pat_ats = XE2_PAT(0, 0, 0, 0, 3, 3);

static const enum xe_gt_type xe2_cache_gt_types[] = {
	XE_GT_TYPE_MAIN,
	XE_GT_TYPE_MEDIA,
};

/**
 * device_xe2_force_wake_get - Acquire a reference to an awake Xe2 GT
 * @iegd_dev: Device owning the forcewake domains
 * @gt_type: Main or media GT domain to wake
 *
 * Return: 0 on acknowledgement or a nested acquisition, -ETIMEDOUT on failure.
 */
static int device_xe2_force_wake_get(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	oal_ktime_t deadline = 0;
	u32 ack = 0;

	oal_mutex_lock(&iegd_dev->fw_lock);

	/* Nested get: the domain is already awake, just take a reference. */
	if (iegd_dev->fw_refcount[gt_type]++ > 0) {
		oal_mutex_unlock(&iegd_dev->fw_lock);
		return 0;
	}

	deadline = oal_ktime_add_ms(oal_ktime_get(), 50);

	mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, FORCEWAKE_GT), XE_FW_GT_MASK | XE_FW_GT);

	do {
		ack = mmio_read32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, FORCEWAKE_ACK_GT_MTL));
		if (ack & XE_FW_GT) {
			oal_mutex_unlock(&iegd_dev->fw_lock);
			return 0;
		}
		oal_udelay(10);
	} while (oal_ktime_before(oal_ktime_get(), deadline));

	oal_err("iegd: force_wake_get GT ACK timeout "
			"(FORCEWAKE_ACK_GT_MTL=0x%08x)\n",
			ack);

	mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, FORCEWAKE_GT), XE_FORCEWAKE_ALL | XE_FW_GT);
	mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, FORCEWAKE_GT), XE_FW_GT_MASK);
	--iegd_dev->fw_refcount[gt_type];

	oal_mutex_unlock(&iegd_dev->fw_lock);
	return -ETIMEDOUT;
}

/**
 * device_xe2_force_wake_put - Release a Xe2 GT forcewake reference
 * @iegd_dev: Device owning the forcewake domains
 * @gt_type: GT domain previously acquired
 *
 * Clears the hardware request when the last reference is released.
 */
static void device_xe2_force_wake_put(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	oal_mutex_lock(&iegd_dev->fw_lock);

	if (iegd_dev->fw_refcount[gt_type] == 0) {
		oal_mutex_unlock(&iegd_dev->fw_lock);
		oal_warn("iegd: force_wake_put with no grip held on GT %d\n", gt_type);
		return;
	}

	if (--iegd_dev->fw_refcount[gt_type] == 0) {
		mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, FORCEWAKE_GT), XE_FW_GT_MASK);
	}

	oal_mutex_unlock(&iegd_dev->fw_lock);
}

/**
 * device_xe2_pat_init - Program the Xe2 PAT and address-translation entry
 * @iegd_dev: Device whose PAT registers are programmed
 * @gt_type: GT domain held awake by the caller
 */
static void device_xe2_pat_init(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	for (u32 i = 0; i < ARRAY_SIZE(xe2_pat_table); i++) { // NOLINT(readability-math-missing-parentheses)
		struct xe_reg reg = XE_REG(_PAT_INDEX(i));		  // NOLINT(readability-math-missing-parentheses)
		mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, reg), xe2_pat_table[i].value);
	}

	mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, XE_REG(_PAT_ATS)), xe2_pat_ats.value);
}

/**
 * device_xe2_flat_ccs_probe - Detect BIOS-enabled flat CCS on Xe2
 * @iegd_dev: Device whose has_flat_ccs flag is updated
 */
static void device_xe2_flat_ccs_probe(struct iegd_device *iegd_dev)
{
	u32 lo = mmio_read32(iegd_dev->mmio_base, XE2_FLAT_CCS_BASE_RANGE_LOWER);

	if (lo & XE2_FLAT_CCS_ENABLE) {
		iegd_dev->has_flat_ccs = true;
		INFO("iegd: flat-CCS enabled in BIOS\n");
	} else {
		iegd_dev->has_flat_ccs = false;
		INFO("iegd: flat-CCS disabled in BIOS -- rendering will be uncompressed\n");
	}
}

const struct iegd_device_platform_ops iegd_device_xe2_ops = {
	.force_wake_get = device_xe2_force_wake_get,
	.force_wake_put = device_xe2_force_wake_put,
	.pat_init = device_xe2_pat_init,
	.flat_ccs_probe = device_xe2_flat_ccs_probe,
	.cache_gt_types = xe2_cache_gt_types,
	.cache_gt_count = ARRAY_SIZE(xe2_cache_gt_types),
	.has_mocs = true,
};
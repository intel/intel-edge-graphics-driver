/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "mocs.h"
#include "device_platform.h"
#include "regs/cmn_gt_regs.h"

/*
 * Xe2/Xe3 canonical MOCS table (Bspec 71582).
 *
 * Bit-for-bit copy of xe's `xe2_mocs_table[]` used on PTL/LNL/BMG.
 */
static const u32 xe2_mocs_table[] = {
	[0] = MOCS_XE2_L3_0_WB | MOCS_L4_3_UC,
	[1] = MOCS_IG_PAT | MOCS_XE2_L3_0_WB | MOCS_L4_3_UC,
	[2] = MOCS_IG_PAT | MOCS_XE2_L3_3_UC | MOCS_L4_0_WB,
	[3] = MOCS_IG_PAT | MOCS_XE2_L3_3_UC | MOCS_L4_3_UC,
	[4] = MOCS_IG_PAT | MOCS_XE2_L3_0_WB | MOCS_L4_0_WB,
};

/* Index used to fill undefined table slots (matches xe's convention). */
#define XE2_MOCS_UNUSED_INDEX 4

/**
 * @brief Program GLOBAL_MOCS[0..15] on the specified GT.
 *
 * @param iegd_dev iegd device.
 * @param gt_type  Target GT; ADJUSTED_REG() applies media GT offset when
 *                 @gt_type is XE_GT_TYPE_MEDIA.
 */
void mocs_init(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	const struct iegd_device_platform_ops *ops = iegd_dev->platform_desc->device_ops;

	if (!ops->has_mocs) {
		return;
	}

	for (u32 i = 0; i < XE2_NUM_MOCS_ENTRIES; i++) {
		u32 value = (i < ARRAY_SIZE(xe2_mocs_table)) ? xe2_mocs_table[i] : xe2_mocs_table[XE2_MOCS_UNUSED_INDEX];
		struct xe_reg reg = XELP_GLOBAL_MOCS(i);
		mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, reg), value);
	}
}

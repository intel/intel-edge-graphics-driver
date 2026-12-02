/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "mocs_platform.h"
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
 * @brief Program the Xe2/Xe3 GLOBAL_MOCS bank on the specified GT.
 *
 * Writes GLOBAL_MOCS[0..15] with the canonical table, filling unused slots
 * with the WB workhorse (entry 4). ADJUSTED_REG() applies the media GT offset
 * when @gt_type is XE_GT_TYPE_MEDIA.
 */
static void mocs_init_xe2(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	for (u32 i = 0; i < XE2_NUM_MOCS_ENTRIES; i++) {
		u32 value = (i < ARRAY_SIZE(xe2_mocs_table)) ? xe2_mocs_table[i] : xe2_mocs_table[XE2_MOCS_UNUSED_INDEX];
		struct xe_reg reg = GLOBAL_MOCS(i);
		mmio_write32(iegd_dev->mmio_base, ADJUSTED_REG(gt_type, reg), value);
	}
}

const struct iegd_mocs_ops iegd_mocs_ptl_ops = {
	.init = mocs_init_xe2,
};

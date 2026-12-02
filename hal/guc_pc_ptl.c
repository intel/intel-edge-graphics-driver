/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "hal.h"
#include "iegd.h"
#include "guc_pc_platform.h"
#include "regs/cmn_gt_regs.h"

static u32 ptl_get_act_freq(struct iegd_device *dev)
{
	u32 value = mmio_read32(dev->mmio_base, MTL_MIRROR_TARGET_WP1);

	return iegd_guc_pc_decode_freq(REG_FIELD_GET(MTL_CAGF_MASK, value));
}

static void ptl_get_freq_caps(struct iegd_device *dev, struct iegd_gt_freq_caps *caps)
{
	u32 cap_reg = mmio_read32(dev->mmio_base, MTL_RP_STATE_CAP);

	caps->rp0 = iegd_guc_pc_decode_freq(REG_FIELD_GET(MTL_RP0_CAP_MASK, cap_reg));
	caps->rpn = iegd_guc_pc_decode_freq(REG_FIELD_GET(MTL_RPN_CAP_MASK, cap_reg));
	caps->rpe = iegd_guc_pc_decode_freq(REG_FIELD_GET(MTL_RPE_MASK, mmio_read32(dev->mmio_base, MTL_GT_RPE_FREQUENCY)));
	caps->rpa = iegd_guc_pc_decode_freq(REG_FIELD_GET(MTL_RPA_MASK, mmio_read32(dev->mmio_base, MTL_GT_RPA_FREQUENCY)));
}

static u32 ptl_read_cstate(struct iegd_device *dev, u32 actual_freq_mhz)
{
	u32 wp1 = 0;

	(void)actual_freq_mhz;
	wp1 = mmio_read32(dev->mmio_base, MTL_MIRROR_TARGET_WP1);
	return (wp1 & MTL_CC_MASK) >> 9;
}

static u32 ptl_eus_per_dss(u32 eu_reg) { return hweight32(eu_reg & XELP_EU_ENA_MASK); }

static u32 ptl_extra_throttle_mask(void) { return 0; }

static u32 ptl_extra_throttle_reasons(u32 raw)
{
	(void)raw;
	return 0;
}

const struct iegd_gt_pm_ops iegd_gt_pm_ptl_ops = {
	.get_act_freq = ptl_get_act_freq,
	.get_freq_caps = ptl_get_freq_caps,
	.read_cstate = ptl_read_cstate,
	.eus_per_dss = ptl_eus_per_dss,
	.extra_throttle_mask = ptl_extra_throttle_mask,
	.extra_throttle_reasons = ptl_extra_throttle_reasons,
};
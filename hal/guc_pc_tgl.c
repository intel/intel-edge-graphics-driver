/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "hal.h"
#include "iegd.h"
#include "guc_pc.h"
#include "guc_pc_platform.h"
#include "regs/cmn_gt_regs.h"

static u32 tgl_get_act_freq(struct iegd_device *dev)
{
	u32 rpstat = mmio_read32(dev->mmio_base, GEN12_RPSTAT1);

	return iegd_guc_pc_decode_freq(REG_FIELD_GET(GEN12_CAGF_MASK, rpstat));
}

static void tgl_get_freq_caps(struct iegd_device *dev, struct iegd_gt_freq_caps *caps)
{
	u32 cap = mmio_read32(dev->mmio_base, GEN6_RP_STATE_CAP);

	caps->rp0 = iegd_guc_pc_decode_freq(REG_FIELD_GET(GEN12_RP0_CAP_MASK, cap) * 3);
	caps->rpn = iegd_guc_pc_decode_freq(REG_FIELD_GET(GEN12_RPN_CAP_MASK, cap) * 3);
	caps->rpe =
		iegd_guc_pc_decode_freq(REG_FIELD_GET(GEN12_RPE_MASK, mmio_read32(dev->mmio_base, GEN10_FREQ_INFO_REC)) * 3);
	/* TGL has no verified pcode-approved RPa source; report it as unknown. */
	caps->rpa = 0;
}

static u32 tgl_read_cstate(struct iegd_device *dev, u32 actual_freq_mhz)
{
	(void)dev;
	return actual_freq_mhz ? 0 : 3;
}

static u32 tgl_eus_per_dss(u32 eu_reg) { return 2 * hweight32(~eu_reg & XELP_EU_ENA_MASK); }

static u32 tgl_extra_throttle_mask(void) { return TGL_PERF_LIMIT_INEFFICIENT_MASK; }

static u32 tgl_extra_throttle_reasons(u32 raw)
{
	return (raw & TGL_PERF_LIMIT_INEFFICIENT_MASK) ? IEGD_THROTTLE_INEFFICIENT : 0;
}

const struct iegd_gt_pm_ops iegd_gt_pm_tgl_ops = {
	.get_act_freq = tgl_get_act_freq,
	.get_freq_caps = tgl_get_freq_caps,
	.read_cstate = tgl_read_cstate,
	.eus_per_dss = tgl_eus_per_dss,
	.extra_throttle_mask = tgl_extra_throttle_mask,
	.extra_throttle_reasons = tgl_extra_throttle_reasons,
};
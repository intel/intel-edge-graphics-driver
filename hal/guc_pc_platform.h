/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef _IEGD_GUC_PC_PLATFORM_H_
#define _IEGD_GUC_PC_PLATFORM_H_

#include "oal.h"
#include "guc_pc.h"

struct iegd_device;

struct iegd_gt_pm_ops
{
	u32 (*get_act_freq)(struct iegd_device *dev);
	void (*get_freq_caps)(struct iegd_device *dev, struct iegd_gt_freq_caps *caps);
	u32 (*read_cstate)(struct iegd_device *dev, u32 actual_freq_mhz);
	u32 (*eus_per_dss)(u32 eu_reg);
	u32 (*extra_throttle_mask)(void);
	u32 (*extra_throttle_reasons)(u32 raw);
};

u32 iegd_guc_pc_decode_freq(u32 raw);

#if IEGD_ENABLE_PTL
extern const struct iegd_gt_pm_ops iegd_gt_pm_ptl_ops;
#endif

#if IEGD_ENABLE_TGL
extern const struct iegd_gt_pm_ops iegd_gt_pm_tgl_ops;
#endif

#endif /* _IEGD_GUC_PC_PLATFORM_H_ */
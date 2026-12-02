/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "mocs.h"
#include "mocs_platform.h"
#include "device_platform.h"

/**
 * @brief Program the MOCS table(s) on the specified GT.
 *
 * Dispatches to the platform's MOCS op (see hal/mocs_ptl.c and hal/mocs_tgl.c):
 * Xe2 (PTL/WCL) programs only GLOBAL_MOCS, while Gen12 (TGL) also programs the
 * separate LNCFCMOCS L3 bank.
 *
 * MOCS is per-GT - despite the `GLOBAL_MOCS` name, each GT owns its own
 * register bank (media GT lives at `0x4000 + MEDIA_GT_GSI_OFFSET`). The
 * hardware clears these registers on GDRST (GRDOM_FULL), so any GT-reset
 * recovery path must re-invoke this function before releasing engines.
 *
 * Ordering: must run before iegd_hw_engines_init() and iegd_guc_init().
 *
 * @param iegd_dev iegd device.
 * @param gt_type Target GT (MAIN or MEDIA). Caller must hold force-wake.
 */
void mocs_init(struct iegd_device *iegd_dev, enum xe_gt_type gt_type)
{
	const struct iegd_device_platform_ops *ops = iegd_dev->platform_desc->device_ops;

	if (!ops->has_mocs) {
		return;
	}

	iegd_dev->platform_desc->mocs_ops->init(iegd_dev, gt_type);
}

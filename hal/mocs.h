/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 Intel Corporation
 */

#ifndef _IEGD_HAL_MOCS_H_
#define _IEGD_HAL_MOCS_H_

#include "hal.h"

struct iegd_device;

/**
 * @brief Program the Xe2/Xe3 MOCS table on the specified GT.
 *
 * Writes GLOBAL_MOCS[0..15] with the canonical 5-entry table from
 * Bspec 71582, filling unused slots with the WB workhorse (entry 4).
 * The bit patterns match xe's `xe2_mocs_table[]` used on PTL/LNL/BMG.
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
void mocs_init(struct iegd_device *iegd_dev, enum xe_gt_type gt_type);

#endif /* _IEGD_HAL_MOCS_H_ */

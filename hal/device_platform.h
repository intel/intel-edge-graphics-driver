/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef _DEVICE_PLATFORM_H_
#define _DEVICE_PLATFORM_H_

#include "hal.h"
#include "iegd.h"

struct iegd_device_platform_ops
{
	int (*force_wake_get)(struct iegd_device *iegd_dev, enum xe_gt_type gt_type);
	void (*force_wake_put)(struct iegd_device *iegd_dev, enum xe_gt_type gt_type);
	void (*pat_init)(struct iegd_device *iegd_dev, enum xe_gt_type gt_type);
	void (*flat_ccs_probe)(struct iegd_device *iegd_dev);
	const enum xe_gt_type *cache_gt_types;
	u32 cache_gt_count;
	bool has_mocs;
	/* Do not initialize or expose render functionality on this platform. */
	bool display_only;
};

#if IEGD_ENABLE_PTL
extern const struct iegd_device_platform_ops iegd_device_xe2_ops;
#endif /* IEGD_ENABLE_PTL */

#if IEGD_ENABLE_TGL
extern const struct iegd_device_platform_ops iegd_device_tgl_ops;
#endif /* IEGD_ENABLE_TGL */

#endif /* _DEVICE_PLATFORM_H_ */

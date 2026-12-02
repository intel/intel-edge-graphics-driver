/* SPDX-License-Identifier: MIT */
/*
 * Copyright (C) 2026 Intel Corporation
 */

#ifndef _MOCS_PLATFORM_H_
#define _MOCS_PLATFORM_H_

#include "hal.h"

struct iegd_device;

/**
 * struct iegd_mocs_ops - Platform-specific MOCS operations
 * @init: Program the platform's MOCS table(s) on the specified GT
 */
struct iegd_mocs_ops
{
	void (*init)(struct iegd_device *iegd_dev, enum xe_gt_type gt_type);
};

#if IEGD_ENABLE_PTL
extern const struct iegd_mocs_ops iegd_mocs_ptl_ops;
#endif /* IEGD_ENABLE_PTL */

#if IEGD_ENABLE_TGL
extern const struct iegd_mocs_ops iegd_mocs_tgl_ops;
#endif /* IEGD_ENABLE_TGL */

#endif /* _MOCS_PLATFORM_H_ */

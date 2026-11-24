/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef _DISPLAY_DP_PLATFORM_H_
#define _DISPLAY_DP_PLATFORM_H_

#include "iegd.h"

struct iegd_display_dp_ops
{
	int (*aux_get_regs)(struct iegd_device *iegd_dev, u8 port, u32 *ctl_reg, u32 *data0_reg);
	int (*aux_init)(struct iegd_device *iegd_dev, u8 port);
	void (*aux_fini)(struct iegd_device *iegd_dev, u8 port);
	u32 (*aux_transaction_control)(u8 port);
	bool aux_before_ddi_io; /* AUX power must be requested while DDI IO is still off */
	u32 aux_data_stride;
	u32 aux_transaction_timeout_us;
};

#if IEGD_ENABLE_DP
extern const struct iegd_display_dp_ops iegd_display_dp_ptl_ops;
extern const struct iegd_display_dp_ops iegd_display_dp_tgl_ops;
#endif

#endif /* _DISPLAY_DP_PLATFORM_H_ */

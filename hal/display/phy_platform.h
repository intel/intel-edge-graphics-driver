/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef _DISPLAY_PHY_PLATFORM_H_
#define _DISPLAY_PHY_PLATFORM_H_

#include "phy.h"

/**
 * struct iegd_display_phy_ops - Platform display PHY backend
 * @phy_pre_init: Optional; initialize PHY analog state before the power wells are enabled
 * @phy_init: Program the PHY/PLL for the given configuration
 * @phy_dp_set_signal_levels: Program DP voltage swing and pre-emphasis
 * @phy_disable: Power down the PHY for a port
 */
struct iegd_display_phy_ops
{
	int (*phy_pre_init)(struct iegd_device *iegd_dev);
	int (*phy_init)(const struct phy_config *config);
	int (*phy_dp_set_signal_levels)(struct iegd_device *iegd_dev, u8 port, u8 voltage_swing, u8 pre_emphasis,
									u8 lane_count, u32 link_rate_khz);
	void (*phy_disable)(struct iegd_device *iegd_dev, u8 port);
};

#if IEGD_ENABLE_PTL
extern const struct iegd_display_phy_ops iegd_display_phy_ptl_ops;
#endif /* IEGD_ENABLE_PTL */

#if IEGD_ENABLE_TGL
extern const struct iegd_display_phy_ops iegd_display_phy_tgl_ops;
#endif /* IEGD_ENABLE_TGL */

#endif /* _DISPLAY_PHY_PLATFORM_H_ */
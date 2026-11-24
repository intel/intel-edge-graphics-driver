/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#include "platform.h"
#include "device_platform.h"
#include "display/phy_ptl.h"
#include "display/output_platform.h"
#include "display/phy_platform.h"

#include "display/dp_platform.h"

extern const struct iegd_gmbus_map_ops iegd_gmbus_map_wcl_ops;

extern const struct iegd_display_power_ops iegd_display_power_ptl_ops;
extern const struct iegd_ggtt_ops iegd_ggtt_ptl_ops;

static const struct iegd_display_phy_info iegd_display_phy_info_wcl = {
	.backend =
		{
			[0] = IEGD_PHY_BACKEND_C10,
			[1] = IEGD_PHY_BACKEND_C10,
			[2] = IEGD_PHY_BACKEND_C20,
			[3] = IEGD_PHY_BACKEND_C20,
		},
};

const struct iegd_platform_desc iegd_platform_desc_wcl = {
	.platform = IEGD_PLATFORM_WCL,
	.name = "Wildcat Lake",
	.num_ddi_ports = 4,		  // DDI-A, DDI-B, TC1, TC2
	.dbuf_size_blocks = 2048, // DBUF S0-S3

	.gmbus_map_ops = &iegd_gmbus_map_wcl_ops,
	.device_ops = &iegd_device_xe2_ops,
	.display_output_ops = &iegd_display_output_ptl_ops,
	.display_power_ops = &iegd_display_power_ptl_ops,
	.display_phy_ops = &iegd_display_phy_ptl_ops,
#if IEGD_ENABLE_DP
	.display_dp_ops = &iegd_display_dp_ptl_ops,
#endif
	.interrupt_ops = &iegd_interrupt_ptl_ops,
	.ggtt_ops = &iegd_ggtt_ptl_ops,

	.display_phy_info = &iegd_display_phy_info_wcl,
};

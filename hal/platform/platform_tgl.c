/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#include "platform.h"
#include "device_platform.h"
#include "display/output_platform.h"
#include "display/phy_platform.h"
#include "display/dp_platform.h"

extern const struct iegd_gmbus_map_ops iegd_gmbus_map_tgl_ops;

extern const struct iegd_display_power_ops iegd_display_power_tgl_ops;
extern const struct iegd_ggtt_ops iegd_ggtt_tgl_ops;

const struct iegd_platform_desc iegd_platform_desc_tgl = {
	.platform = IEGD_PLATFORM_TGL,
	.name = "Tiger Lake",
	.num_ddi_ports = 3,		  // Combo PHY DDI-A/B/C only
	.dbuf_size_blocks = 1024, // DBUF S0 only

	.gmbus_map_ops = &iegd_gmbus_map_tgl_ops,
	.device_ops = &iegd_device_tgl_ops,
	.display_output_ops = &iegd_display_output_tgl_ops,
	.display_power_ops = &iegd_display_power_tgl_ops,
	.display_phy_ops = &iegd_display_phy_tgl_ops,
#if IEGD_ENABLE_DP
	.display_dp_ops = &iegd_display_dp_tgl_ops,
#endif
	.interrupt_ops = &iegd_interrupt_tgl_ops,
	.ggtt_ops = &iegd_ggtt_tgl_ops,
	.display_phy_info = 0, // No display PHY info for Tiger Lake
};

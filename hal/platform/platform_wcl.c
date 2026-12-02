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
#include "guc.h"
#include "guc_platform.h"
#if IEGD_ENABLE_RENDER
#include "guc_pc_platform.h"
#endif

extern const struct iegd_gmbus_map_ops iegd_gmbus_map_wcl_ops;

extern const struct iegd_display_power_ops iegd_display_power_ptl_ops;
extern const struct iegd_ggtt_ops iegd_ggtt_ptl_ops;
#if IEGD_ENABLE_RENDER
extern const struct iegd_ppgtt_ops iegd_ppgtt_ptl_ops;
extern const struct iegd_mocs_ops iegd_mocs_ptl_ops;
extern const struct iegd_lrc_ops iegd_lrc_ptl_ops;
#endif

static const struct iegd_display_phy_info iegd_display_phy_info_wcl = {
	.backend =
		{
			[0] = IEGD_PHY_BACKEND_C10,
			[1] = IEGD_PHY_BACKEND_C10,
			[2] = IEGD_PHY_BACKEND_C20,
			[3] = IEGD_PHY_BACKEND_C20,
		},
};

#if IEGD_ENABLE_RENDER
MODULE_FIRMWARE("iegd/ptl_guc_70.bin");

static u32 guc_mocs_index_wcl(void) { return 2; }

/* WCL GuC operations - currently generic, can be specialized per-platform */
static const struct iegd_guc_ops iegd_guc_ops_wcl = {
	.init = iegd_guc_init,
	.fini = iegd_guc_fini,
	.reload = iegd_guc_reload,
	.wopcm_reinit = iegd_guc_wopcm_reinit,
	.mocs_index = guc_mocs_index_wcl,
};

static const struct iegd_guc_fw_info iegd_guc_fw_info_wcl = {
	.path = "iegd/ptl_guc_70.bin",
	.ops = &iegd_guc_ops_wcl,
};
#endif

const struct iegd_platform_desc iegd_platform_desc_wcl = {
	.platform = IEGD_PLATFORM_WCL,
	.name = "Wildcat Lake",
	.num_ddi_ports = 4,		  // DDI-A, DDI-B, TC1, TC2
	.dbuf_size_blocks = 2048, // DBUF S0-S3
	.caps = IEGD_CAPS_WCL,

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
#if IEGD_ENABLE_RENDER
	.guc_fw_info = &iegd_guc_fw_info_wcl,
	.gt_pm_ops = &iegd_gt_pm_ptl_ops,
	.ppgtt_ops = &iegd_ppgtt_ptl_ops,
	.mocs_ops = &iegd_mocs_ptl_ops,
	.lrc_ops = &iegd_lrc_ptl_ops,
#endif

	.display_phy_info = &iegd_display_phy_info_wcl,
};

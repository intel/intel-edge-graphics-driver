/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2026 Intel Corporation
 */
#include "platform.h"
#include "device_platform.h"
#include "display/output_platform.h"
#include "display/phy_platform.h"
#include "display/dp_platform.h"
#include "guc.h"
#include "guc_platform.h"
#if IEGD_ENABLE_RENDER
#include "guc_pc_platform.h"
#endif

extern const struct iegd_gmbus_map_ops iegd_gmbus_map_tgl_ops;

extern const struct iegd_display_power_ops iegd_display_power_tgl_ops;
extern const struct iegd_ggtt_ops iegd_ggtt_tgl_ops;
#if IEGD_ENABLE_RENDER
extern const struct iegd_ppgtt_ops iegd_ppgtt_tgl_ops;
extern const struct iegd_mocs_ops iegd_mocs_tgl_ops;
extern const struct iegd_lrc_ops iegd_lrc_tgl_ops;
#endif

#if IEGD_ENABLE_RENDER
MODULE_FIRMWARE("iegd/tgl_guc_70.bin");

static u32 guc_mocs_index_tgl(void) { return 3; }

/* TGL GuC operations - currently generic, can be specialized per-platform */
static const struct iegd_guc_ops iegd_guc_ops_tgl = {
	.init = iegd_guc_init,
	.fini = iegd_guc_fini,
	.reload = iegd_guc_reload,
	.wopcm_reinit = iegd_guc_wopcm_reinit,
	.mocs_index = guc_mocs_index_tgl,
};

static const struct iegd_guc_fw_info iegd_guc_fw_info_tgl = {
	.path = "iegd/tgl_guc_70.bin",
	.ops = &iegd_guc_ops_tgl,
};
#endif

const struct iegd_platform_desc iegd_platform_desc_tgl = {
	.platform = IEGD_PLATFORM_TGL,
	.name = "Tiger Lake",
	.num_ddi_ports = IEGD_ENABLE_TGL_DKL ? 5 : 3, // Combo DDI-A/B/C, plus DDI 3 and 4 (Dekel PHY) when enabled
	.dbuf_size_blocks = 1024,					  // DBUF S0 only
	.caps = IEGD_CAPS_TGL,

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
#if IEGD_ENABLE_RENDER
	.guc_fw_info = &iegd_guc_fw_info_tgl,
	.gt_pm_ops = &iegd_gt_pm_tgl_ops,
	.ppgtt_ops = &iegd_ppgtt_tgl_ops,
	.mocs_ops = &iegd_mocs_tgl_ops,
	.lrc_ops = &iegd_lrc_tgl_ops,
#endif
	.display_phy_info = 0, // No display PHY info for Tiger Lake
};

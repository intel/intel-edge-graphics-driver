/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#ifndef _DISPLAY_OUTPUT_PLATFORM_H_
#define _DISPLAY_OUTPUT_PLATFORM_H_

#include "init.h"
#include "iegd_types.h"

/**
 * struct iegd_display_output_ops - Display output operations for a platform
 * @configure_pipe_misc: Configure miscellaneous pipe settings
 * @configure_pipe_runtime_controls: Configure runtime controls for a pipe
 * @normalize_tiling: Normalize the display tiling format
 * @configure_cdclk: Configure the CD clock
 * @enable_trans_ddi_func: Enable the transcoder DDI function
 * @enable_ddi_buf: Enable the DDI buffer
 * @disable_ddi_buf: Disable the DDI buffer
 * @reset_shared_display_state: Reset the shared display state
 * @ddi_buf_ctl_reg: Get the DDI buffer control register for a given port
 * @plane_wm_num_levels: Number of plane watermark levels supported by the platform
 * @has_sagv_wm: Whether the platform has a distinct plane SAGV watermark register
 */
struct iegd_display_output_ops
{
	int (*configure_pipe_misc)(u8 pipe);
	int (*configure_pipe_runtime_controls)(u8 pipe, u32 width, u32 height, u32 pxl_clk_khz, u32 refresh_rate,
										   bool is_dp);
	enum display_tiling (*normalize_tiling)(enum display_tiling tiling);
	int (*configure_cdclk)(u32 pixel_clock_khz);
	int (*enable_trans_ddi_func)(struct iegd_device *iegd_dev, u8 pipe, u8 port, u8 lane_count,
								 const struct display_proto_ops *proto_ops, bool hsync_positive, bool vsync_positive);
	int (*enable_ddi_buf)(struct iegd_device *iegd_dev, u8 port, u8 lane_count,
						  const struct display_proto_ops *proto_ops);
	void (*disable_ddi_buf)(struct iegd_device *iegd_dev, u8 port);
	void (*reset_shared_display_state)(void);
	u32 (*ddi_buf_ctl_reg)(u8 port);
	u8 plane_wm_num_levels;
	bool has_sagv_wm;
};

#if IEGD_ENABLE_PTL
extern const struct iegd_display_output_ops iegd_display_output_ptl_ops;
#endif /* IEGD_ENABLE_PTL */

#if IEGD_ENABLE_TGL
extern const struct iegd_display_output_ops iegd_display_output_tgl_ops;
#endif /* IEGD_ENABLE_TGL */

#endif /* _DISPLAY_OUTPUT_PLATFORM_H_ */
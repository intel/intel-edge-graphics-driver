/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 */

#include "output_platform.h"
#include "hal.h"

/**
 * configure_pipe_misc - Configure PIPE_MISC register for the specified pipe
 * @iegd_dev: IEGD device providing the platform-specific output backend
 * @pipe: Pipe number
 *
 * Return: 0 on success, negative error code on failure
 */
int configure_pipe_misc(struct iegd_device *iegd_dev, u8 pipe)
{
	return iegd_dev->platform_desc->display_output_ops->configure_pipe_misc(pipe);
}

/**
 * configure_pipe_runtime_controls - Configure runtime controls for the specified pipe
 * @iegd_dev: IEGD device providing the platform-specific output backend
 * @pipe: Pipe number
 * @width: Display width in pixels
 * @height: Display height in pixels
 * @pxl_clk_khz: Pixel clock in kHz
 * @refresh_rate: Refresh rate in Hz
 * @is_dp: Indicates if the output is DisplayPort
 *
 * Return: 0 on success, negative error code on failure
 */
int configure_pipe_runtime_controls(struct iegd_device *iegd_dev, u8 pipe, u32 width, u32 height, u32 pxl_clk_khz,
									u32 refresh_rate, bool is_dp)
{
	return iegd_dev->platform_desc->display_output_ops->configure_pipe_runtime_controls(
		pipe, width, height, pxl_clk_khz, refresh_rate, is_dp);
}

/**
 * normalize_tiling - Normalize the display tiling mode for the platform
 * @iegd_dev: IEGD device providing the platform-specific output backend
 * @tiling: Display tiling mode
 *
 * Return: Normalized display tiling mode
 */
enum display_tiling normalize_tiling(struct iegd_device *iegd_dev, enum display_tiling tiling)
{
	return iegd_dev->platform_desc->display_output_ops->normalize_tiling(tiling);
}

/**
 * configure_cdclk - Configure the CDCLK (Core Display Clock) for the platform
 * @iegd_dev: IEGD device providing the platform-specific output backend
 * @pixel_clock_khz: Pixel clock in kHz
 *
 * Return: 0 on success, negative error code on failure
 */
int configure_cdclk(struct iegd_device *iegd_dev, u32 pixel_clock_khz)
{
	return iegd_dev->platform_desc->display_output_ops->configure_cdclk(pixel_clock_khz);
}

/**
 * enable_trans_ddi_func - Route transcoder to DDI port and program sync polarity
 * @iegd_dev: IEGD device providing the platform-specific output backend
 * @pipe: Pipe number
 * @port: DDI port number
 * @lane_count: Number of active lanes (1, 2, or 4)
 * @proto_ops: Pointer to the display protocol operations structure.
 * @hsync_positive: Horizontal sync polarity
 * @vsync_positive: Vertical sync polarity
 *
 * Programs TRANS_DDI_FUNC_CTL so the selected transcoder outputs through
 * the requested DDI port in HDMI or DP mode.
 *
 * Return: 0 on success, negative error code on failure
 */
int enable_trans_ddi_func(struct iegd_device *iegd_dev, u8 pipe, u8 port, u8 lane_count,
						  const struct display_proto_ops *proto_ops, bool hsync_positive, bool vsync_positive)
{
	return iegd_dev->platform_desc->display_output_ops->enable_trans_ddi_func(
		iegd_dev, pipe, port, lane_count, proto_ops, hsync_positive, vsync_positive);
}

/**
 * enable_ddi_buf - Enable the DDI buffer for a port
 * @iegd_dev: IEGD device providing the platform-specific output backend
 * @port: DDI port number
 * @lane_count: Number of lanes (1, 2, or 4)
 * @proto_ops: Active protocol ops (for PORT_BUF_CTL1 width encoding)
 *
 * Protocol-agnostic DDI buffer bring-up.  Exposed so the DP protocol module
 * can bounce the DDI buffer in-place during its link-training retry/fallback
 * sequence (PHY reprogram between attempts requires the buffer to be cycled).
 *
 * Return: 0 on success, negative error code on failure
 */
int enable_ddi_buf(struct iegd_device *iegd_dev, u8 port, u8 lane_count, const struct display_proto_ops *proto_ops)
{
	return iegd_dev->platform_desc->display_output_ops->enable_ddi_buf(iegd_dev, port, lane_count, proto_ops);
}

/**
 * disable_ddi_buf - Disable the DDI buffer for a port
 * @iegd_dev: IEGD device providing the platform-specific output backend
 * @port: DDI port number
 *
 * Clears the DDI buffer enable bit.  Exposed alongside enable_ddi_buf() for the
 * DP module's in-place PHY-bounce retrain sequence.
 */
void disable_ddi_buf(struct iegd_device *iegd_dev, u8 port)
{
	return iegd_dev->platform_desc->display_output_ops->disable_ddi_buf(iegd_dev, port);
}

/**
 * reset_shared_display_state - Reset cached output state after display cleanup
 * @iegd_dev: Device providing the optional platform reset callback
 */
void reset_shared_display_state(struct iegd_device *iegd_dev)
{
	if (iegd_dev->platform_desc->display_output_ops->reset_shared_display_state) {
		iegd_dev->platform_desc->display_output_ops->reset_shared_display_state();
	}
}

// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * HDMI protocol delegation helpers.
 */

#include "oal.h"
#include "hal.h"
#include "cmn_display_regs.h"
#include "display/init.h"
#include "display/ops.h"
#include "display/hdmi.h"

/**
 * hdmi_prepare_session - HDMI-specific session preparation
 * @pipe: Pipe index
 *
 * Clears stale DP transport and DP-specific transcoder registers that can
 * persist across protocol switches on the same pipe.
 */
static void hdmi_prepare_session(u8 pipe)
{
	u32 tp_ctl = 0;

	hal_read_reg(TRANS_OFFSET(pipe) + DP_TP_CTL, &tp_ctl);
	if (tp_ctl) {
		DBG("iegd: pipe %u: clearing stale DP_TP_CTL (0x%x) before HDMI init\n", pipe, tp_ctl);
		hal_write_reg(TRANS_OFFSET(pipe) + DP_TP_CTL, 0);
	}

	hal_write_reg(TRANS_OFFSET(pipe) + TRANS_MSA_MISC, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_DATA_M1, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_DATA_N1, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_LINK_M1, 0);
	hal_write_reg(TRANS_OFFSET(pipe) + PIPE_LINK_N1, 0);
}

/**
 * hdmi_trans_ddi_proto_bits - HDMI-specific TRANS_DDI protocol bits
 * @hsync_positive: true for +Hsync polarity
 * @vsync_positive: true for +Vsync polarity
 *
 * Return: protocol-related bits for TRANS_DDI_FUNC_CTL
 */
static u32 hdmi_trans_ddi_proto_bits(bool hsync_positive, bool vsync_positive)
{
	u32 bits = TRANS_DDI_MODE_SELECT_DVI;

	if (hsync_positive) {
		bits |= TRANS_DDI_PHSYNC;
	}
	if (vsync_positive) {
		bits |= TRANS_DDI_PVSYNC;
	}

	return bits;
}

/**
 * hdmi_port_buf_ctl1_width - HDMI-specific PORT_BUF_CTL1 width mapping
 * @lane_count: Active lane count
 * @width_bits: Output width field bits
 *
 * Return: 0 on success, negative error code on invalid @lane_count
 */
static int hdmi_port_buf_ctl1_width(UNUSED u8 lane_count, u32 *width_bits)
{
	*width_bits = XELPDP_PORT_BUF_CTL1_PORT_WIDTH_X4;
	return 0;
}

/**
 * hdmi_validate_mode - Validate HDMI mode and return pixel clock
 * @mode: Mode lookup result from display_find_mode_info()
 * @width: Requested width in pixels
 * @height: Requested height in pixels
 * @pxl_clk_khz: Output pixel clock in kHz
 *
 * Return: 0 on success, negative error code on failure
 */
static int hdmi_validate_mode(const struct display_mode_info *mode, u32 width, u32 height, UNUSED u32 refresh_rate,
							  u32 *pxl_clk_khz)
{
	if (!mode) {
		ERR("iegd: Unsupported resolution %ux%u\n", width, height);
		ERR("       Supported HDMI: 640x480, 1024x768, 1280x720, 1920x1080, 2560x1440 @60Hz; 3840x2160 @30Hz\n");
		return -EINVAL;
	}

	*pxl_clk_khz = mode->pixel_clock_khz;
	return 0;
}

/**
 * hdmi_teardown_session - HDMI teardown hook for protocol lifecycle parity
 * @iegd_dev: IEGD device context (unused)
 * @port: DDI port number (unused)
 * @pipe: Pipe index (unused)
 */
static void hdmi_teardown_session(UNUSED struct iegd_device *iegd_dev, UNUSED u8 port, UNUSED u8 pipe) {}

/**
 * hdmi_prepare_phy - HDMI PHY prepare hook for protocol lifecycle parity
 * @iegd_dev: IEGD device context (unused)
 * @phy_cfg: PHY configuration (unused)
 * @pxl_clk_khz: Pixel clock in kHz (unused)
 */
static void hdmi_prepare_phy(UNUSED struct iegd_device *iegd_dev, UNUSED struct phy_config *phy_cfg,
							 UNUSED u32 pxl_clk_khz)
{}

/**
 * hdmi_prepare_link - HDMI link prepare hook for protocol lifecycle parity
 * @iegd_dev: IEGD device context (unused)
 * @port: DDI port number (unused)
 * @pipe: Pipe index (unused)
 * @lane_count: Number of active lanes (unused)
 * @link_rate_khz: Link rate in kHz (unused)
 *
 * Return: 0 (no-op for HDMI)
 */
static int hdmi_prepare_link(UNUSED struct iegd_device *iegd_dev, UNUSED u8 port, UNUSED u8 pipe, UNUSED u8 lane_count,
							 UNUSED u32 link_rate_khz)
{
	return 0;
}

/**
 * hdmi_finish_link - HDMI link finish hook for protocol lifecycle parity
 * @iegd_dev: IEGD device context (unused)
 * @port: DDI port number (unused)
 * @pipe: Pipe index (unused)
 * @pxl_clk_khz: Pixel clock in kHz (unused)
 * @lane_count: Programmed lane count, in/out (unused)
 *
 * Return: 0 (no-op for HDMI)
 */
static int hdmi_finish_link(UNUSED struct iegd_device *iegd_dev, UNUSED u8 port, UNUSED u8 pipe, UNUSED u32 pxl_clk_khz,
							UNUSED u8 *lane_count)
{
	return 0;
}

/**
 * hdmi_cleanup_port - HDMI port cleanup hook for protocol lifecycle parity
 * @port: DDI port number (unused)
 * @pipe: Pipe index (unused)
 */
static void hdmi_cleanup_port(UNUSED struct iegd_device *iegd_dev, UNUSED u8 port, UNUSED u8 pipe) {}

static const struct display_proto_ops hdmi_ops = {
	.panel_type = DISPLAY_PANEL_HDMI,
	.validate_mode = hdmi_validate_mode,
	.teardown_session = hdmi_teardown_session,
	.prepare_phy = hdmi_prepare_phy,
	.prepare_session = hdmi_prepare_session,
	.trans_ddi_proto_bits = hdmi_trans_ddi_proto_bits,
	.port_buf_ctl1_width = hdmi_port_buf_ctl1_width,
	.prepare_link = hdmi_prepare_link,
	.finish_link = hdmi_finish_link,
	.cleanup_port = hdmi_cleanup_port,
};

/**
 * display_hdmi_get_ops - Return HDMI protocol ops table
 *
 * Return: Pointer to static HDMI protocol ops
 */
const struct display_proto_ops *display_hdmi_get_ops(void) { return &hdmi_ops; }

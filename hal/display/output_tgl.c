/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "hal.h"
#include "display/ops.h"
#include "display/output_platform.h"
#include "regs/cmn_display_regs.h"

/**
 * configure_pipe_misc_tgl - Configure a Gen12 pipe for 8-bpc RGB output
 * @pipe: Display pipe number
 *
 * Return: 0 on success, -EINVAL for an invalid pipe.
 */
static int configure_pipe_misc_tgl(u8 pipe)
{
	u32 val = GEN12_PIPE_MISC_BPC_8 | GEN12_PIPE_MISC_PIXEL_ROUNDING_TRUNC;

	if (pipe > IEGD_MAX_PIPE) {
		return -EINVAL;
	}

	hal_write_reg(GEN12_PIPE_MISC(pipe), val);
	INFO("iegd: TGL PIPE_MISC[%u] configured to 8bpc RGB with pixel truncation (0x%x)\n", pipe, val);
	return 0;
}

/**
 * configure_pipe_runtime_controls_tgl - Program Gen12 pipe runtime controls
 * @pipe: Display pipe number
 * @width: Active mode width in pixels
 * @height: Active mode height in pixels
 * @pxl_clk_khz: Pixel clock in kHz
 * @refresh_rate: Refresh rate in Hz
 * @is_dp: Whether to use DisplayPort mode timings
 *
 * Sets MBUS credits, pixel rounding, and the bounded watermark line time.
 *
 * Return: 0 on success, -EINVAL for an invalid pipe or zero pixel clock.
 */
static int configure_pipe_runtime_controls_tgl(u8 pipe, u32 width, u32 height, u32 pxl_clk_khz, u32 refresh_rate,
											   bool is_dp)
{
	u32 mbus_val = GEN12_MBUS_DBOX_I_CREDIT(2) | GEN12_MBUS_DBOX_B2B_TRANSACTIONS_MAX(16) |
				   GEN12_MBUS_DBOX_B2B_TRANSACTIONS_DELAY(1) | GEN12_MBUS_DBOX_REGULATE_B2B_TRANSACTIONS_EN |
				   GEN12_MBUS_DBOX_BW_CREDIT(2) | GEN12_MBUS_DBOX_B_CREDIT(12) | GEN12_MBUS_DBOX_A_CREDIT(2);
	u32 chicken_val = 0;
	u32 htotal = 0;
	u32 line_time = 0;

	if (pipe > IEGD_MAX_PIPE) {
		return -EINVAL;
	}
	if (!pxl_clk_khz) {
		ERR("iegd: TGL pipe %u: pixel clock is zero, cannot compute WM_LINETIME\n", pipe);
		return -EINVAL;
	}

	hal_write_reg(GEN12_PIPE_MBUS_DBOX_CTL(pipe), mbus_val);

	hal_read_reg(GEN12_PIPE_CHICKEN(pipe), &chicken_val);
	chicken_val |= GEN12_PIPE_CHICKEN_PER_PIXEL_ALPHA_BYPASS_EN | GEN12_PIPE_CHICKEN_PIXEL_ROUNDING_TRUNC_FB_PASSTHRU;
	hal_write_reg(GEN12_PIPE_CHICKEN(pipe), chicken_val);

	htotal = display_get_htotal(width, height, refresh_rate, is_dp);
	line_time = GEN12_WM_LINETIME_CALC(htotal, pxl_clk_khz);
	if (line_time > 0x1ff) {
		line_time = 0x1ff;
	}
	hal_write_reg(GEN12_WM_LINETIME(pipe), GEN12_HSW_LINETIME(line_time));

	INFO("iegd: TGL runtime controls pipe %u: MBUS=0x%x CHICKEN=0x%x WM_LINETIME=%u (%ux%u@%u)\n", pipe, mbus_val,
		 chicken_val, line_time, width, height, refresh_rate);
	return 0;
}

/**
 * normalize_tiling_tgl - Restrict TGL scanout to linear tiling
 * @tiling: Requested display tiling mode
 *
 * Return: DISPLAY_TILING_LINEAR regardless of the requested mode.
 */
static enum display_tiling normalize_tiling_tgl(enum display_tiling tiling)
{
	return tiling == DISPLAY_TILING_LINEAR ? tiling : DISPLAY_TILING_LINEAR;
}

/**
 * configure_cdclk_tgl - Validate the BIOS CDCLK against the requested pixel rate
 * @pixel_clock_khz: Pixel clock of the target mode in kHz
 *
 * Gen12 has no CDCLK squash divider and requires a PCODE voltage-level
 * handshake around any CDCLK change, so the Xe3LPD programming sequence must
 * not run here.  Keep the BIOS/GOP operating point and only report whether it
 * satisfies the mode. Gen12 processes two pixels per CDCLK cycle, so the
 * minimum CDCLK is half the pixel rate, rounded up.
 *
 * Return: 0 if the retained CDCLK suffices, -EINVAL otherwise.
 */
static int configure_cdclk_tgl(u32 pixel_clock_khz)
{
	u32 val = 0;
	u32 cdclk_khz = 0;
	u32 min_cdclk_khz = DIV_ROUND_UP(pixel_clock_khz, 2);

	hal_read_reg(CDCLK_CTL, &val);
	cdclk_khz = ((val & GEN12_CDCLK_FREQ_DECIMAL_MASK) * 500u) + 1000u;

	if (cdclk_khz < min_cdclk_khz) {
		ERR("iegd: TGL CDCLK %u kHz is below the %u kHz minimum for a %u kHz pixel clock\n", cdclk_khz, min_cdclk_khz,
			pixel_clock_khz);
		return -EINVAL;
	}

	INFO("iegd: TGL CDCLK %u kHz retained from BIOS for %u kHz pixel clock\n", cdclk_khz, pixel_clock_khz);
	return 0;
}

/**
 * tgl_ddi_width_from_lane_count - Encode the Gen12 DDI buffer lane width
 * @lane_count: Number of active lanes (1, 2, or 4)
 * @width: Receives the register field on success
 *
 * Return: 0 on success, -EINVAL for an unsupported lane count.
 */
static int tgl_ddi_width_from_lane_count(u8 lane_count, u32 *width)
{
	switch (lane_count) {
	case 1:
		*width = GEN12_DDI_BUF_PORT_WIDTH_1X;
		return 0;
	case 2:
		*width = GEN12_DDI_BUF_PORT_WIDTH_2X;
		return 0;
	case 4:
		*width = GEN12_DDI_BUF_PORT_WIDTH_4X;
		return 0;
	default:
		return -EINVAL;
	}
}

/**
 * enable_trans_ddi_func_tgl - Connect a Gen12 transcoder to a combo DDI port
 * @iegd_dev: Device context; its platform descriptor bounds the port number
 * @pipe: Display pipe and transcoder number
 * @port: Combo DDI port number (0=A, 1=B, 2=C)
 * @lane_count: DP lane count (1, 2, or 4); HDMI requires four lanes
 * @proto_ops: Protocol operations identifying HDMI or DP SST
 * @hsync_positive: Whether horizontal sync polarity is positive
 * @vsync_positive: Whether vertical sync polarity is positive
 *
 * Return: 0 on success, -EINVAL for an invalid pipe, port, or lane count.
 */
static int enable_trans_ddi_func_tgl(struct iegd_device *iegd_dev, u8 pipe, u8 port, u8 lane_count,
									 const struct display_proto_ops *proto_ops, bool hsync_positive,
									 bool vsync_positive)
{
	u32 val = 0;
	u32 cur = 0;
	bool is_hdmi = (proto_ops->panel_type == DISPLAY_PANEL_HDMI);

	if (pipe > IEGD_MAX_PIPE || port >= iegd_dev->platform_desc->num_ddi_ports) {
		ERR("Invalid Gen12 pipe %u or port %u for TRANS_DDI_FUNC_CTL\n", pipe, port);
		return -EINVAL;
	}
	if ((lane_count != 1 && lane_count != 2 && lane_count != 4) || (is_hdmi && lane_count != 4)) {
		ERR("Gen12 output supports DP with one, two, or four lanes and four-lane HDMI\n");
		return -EINVAL;
	}

	val = GEN12_TRANS_DDI_FUNC_ENABLE | GEN12_TRANS_DDI_SELECT_FROM_PORT(port) |
		  (is_hdmi ? GEN12_TRANS_DDI_MODE_HDMI : GEN12_TRANS_DDI_MODE_DP_SST) | GEN12_TRANS_DDI_BPC_8 |
		  GEN12_TRANS_DDI_PORT_WIDTH(lane_count);
	if (hsync_positive) {
		val |= GEN12_TRANS_DDI_PHSYNC;
	}
	if (vsync_positive) {
		val |= GEN12_TRANS_DDI_PVSYNC;
	}

	/*
	 * Port width/select cannot change while enabled.  Also drop ENABLE when
	 * rewriting an identical value so the function sees a fresh enable edge
	 * after link training (the cold-boot recovery re-enable depends on it).
	 */
	hal_read_reg(GEN12_TRANS_DDI_FUNC_CTL(pipe), &cur);
	if (cur & GEN12_TRANS_DDI_FUNC_ENABLE) {
		hal_write_reg(GEN12_TRANS_DDI_FUNC_CTL(pipe), cur & ~GEN12_TRANS_DDI_FUNC_ENABLE);
	}
	hal_write_reg(GEN12_TRANS_DDI_FUNC_CTL(pipe), val);
	return 0;
}

/**
 * enable_ddi_buf_tgl - Enable a Gen12 DDI buffer and wait for it to leave idle
 * @iegd_dev: Device context; its platform descriptor bounds the port number
 * @port: Combo DDI port number (0=A, 1=B, 2=C)
 * @lane_count: DP lane count (1, 2, or 4); HDMI requires four lanes
 * @proto_ops: Protocol operations identifying HDMI or DisplayPort
 *
 * Return: 0 on success, -EINVAL for invalid input, or -ETIMEDOUT if still idle.
 */
static int enable_ddi_buf_tgl(struct iegd_device *iegd_dev, u8 port, u8 lane_count,
							  const struct display_proto_ops *proto_ops)
{
	u32 val = 0;
	u32 width = 0;
	int index = 0;
	bool is_hdmi = (proto_ops->panel_type == DISPLAY_PANEL_HDMI);

	if (port >= iegd_dev->platform_desc->num_ddi_ports) {
		ERR("Invalid Gen12 port %u for DDI buffer\n", port);
		return -EINVAL;
	}
	if (tgl_ddi_width_from_lane_count(lane_count, &width) || (is_hdmi && lane_count != 4)) {
		ERR("Gen12 DDI buffer supports DP with one, two, or four lanes and four-lane HDMI\n");
		return -EINVAL;
	}

	hal_read_reg(GEN12_DDI_BUF_CTL(port), &val);
	val &= ~GEN12_DDI_BUF_WIDTH_MASK;
	val |= DDI_BUF_ENABLE | width;
	hal_write_reg(GEN12_DDI_BUF_CTL(port), val);

	for (index = 0; index < 50; index++) {
		hal_read_reg(GEN12_DDI_BUF_CTL(port), &val);
		if (!(val & GEN12_DDI_BUF_IDLE_STATUS)) {
			return 0;
		}
		oal_udelay(10);
	}
	ERR("Gen12 DDI-%c buffer idle status did not clear\n", 'A' + port);
	return -ETIMEDOUT;
}

/**
 * disable_ddi_buf_tgl - Disable a Gen12 DDI buffer and check its idle state
 * @iegd_dev: Device context; its platform descriptor bounds the port number
 * @port: Combo DDI port number (0=A, 1=B, 2=C); other ports are ignored
 *
 * Reports a warning if the buffer does not become idle.
 */
static void disable_ddi_buf_tgl(struct iegd_device *iegd_dev, u8 port)
{
	u32 val = 0;

	if (port >= iegd_dev->platform_desc->num_ddi_ports) {
		return;
	}

	hal_read_reg(GEN12_DDI_BUF_CTL(port), &val);

	// Check if already disabled
	if ((val & DDI_BUF_ENABLE) != 0) {
		hal_write_reg(GEN12_DDI_BUF_CTL(port), val & ~DDI_BUF_ENABLE);

		if (hal_wait_for_set_reg(GEN12_DDI_BUF_CTL(port), GEN12_DDI_BUF_IDLE_STATUS, 500)) {
			IEGD_WARN("iegd: DDI-%c PHY idle timeout on disable\n", 'A' + port);
		}

		INFO("iegd: DDI-%c buffer disabled\n", 'A' + port);
	} else {
		INFO("iegd: DDI-%c buffer already disabled\n", 'A' + port);
		// check buf idle status
		if ((val & GEN12_DDI_BUF_IDLE_STATUS) == 0) {
			IEGD_WARN("iegd: DDI-%c buffer is disabled, but idle status is not set\n", 'A' + port);
		}
	}
}

/**
 * ddi_buf_ctl_reg_tgl - Locate the Gen12 DDI buffer control register
 * @port: Combo DDI port number
 *
 * Return: MMIO offset of the port's DDI_BUF_CTL register.
 */
static u32 ddi_buf_ctl_reg_tgl(u8 port) { return GEN12_DDI_BUF_CTL(port); }

const struct iegd_display_output_ops iegd_display_output_tgl_ops = {
	.configure_pipe_misc = configure_pipe_misc_tgl,
	.configure_pipe_runtime_controls = configure_pipe_runtime_controls_tgl,
	.normalize_tiling = normalize_tiling_tgl,
	.configure_cdclk = configure_cdclk_tgl,
	.enable_trans_ddi_func = enable_trans_ddi_func_tgl,
	.enable_ddi_buf = enable_ddi_buf_tgl,
	.disable_ddi_buf = disable_ddi_buf_tgl,
	.reset_shared_display_state = NULL,
	.ddi_buf_ctl_reg = ddi_buf_ctl_reg_tgl,
	.plane_wm_num_levels = 8, // Number of plane watermark levels supported
	.has_sagv_wm = false,
};

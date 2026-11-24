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
 * struct ptl_cdclk_entry - one row in the PTL CDCLK frequency table
 * @cdclk_khz:    Resulting CDCLK in kHz
 * @ratio:        PLL ratio — VCO = CDCLK_REFCLK_KHZ × ratio
 * @waveform:     16-bit squash waveform (CDCLK = VCO × popcount/16 / 2)
 * @throttle_min: (MDCLK/CDCLK) - 1 — programs MBUS_CTL.TranslationThrottleMin
 *               and DBUF_CTL.MinTrackerStateService after any CDCLK change
 */
struct ptl_cdclk_entry
{
	u32 cdclk_khz;
	u16 waveform;
	u8 ratio;
	u8 throttle_min;
};

/*
 * PTL (Xe3LPD) CDCLK frequency table — refclk = 38400 kHz.
 *
 * Derived from xe3lpd_cdclk_table in drivers/gpu/drm/i915/display/intel_cdclk.c.
 *
 * Entries with ratio=16 use a squash waveform to fractionally divide the
 * 614.4 MHz VCO (38400 × 16) and cover 153.6–307.2 MHz.  Entries with
 * ratio > 16 use waveform=0xffff (no squash) and cover 326.4–537.6 MHz.
 *
 * CDCLK = (38400 × ratio) × popcount(waveform) / 16 / 2   kHz
 *
 * throttle_min = (MDCLK / CDCLK) - 1 where MDCLK = VCO (ratio × 38400):
 *   ratio 4:1 (CDCLK 153.6–192 MHz):   throttle_min = 3
 *   ratio 3:1 (CDCLK 211.2–288 MHz):   throttle_min = 2
 *   ratio 2:1 (CDCLK 307.2–537.6 MHz): throttle_min = 1
 *
 * The table is sorted ascending; configure_cdclk() picks the first entry
 * with cdclk_khz ≥ ceil(pixel_clock_khz / 2).
 */
static const struct ptl_cdclk_entry ptl_cdclk_table[] = {
	{153600, 0xaaaa, 16, 3}, /* MDCLK/CDCLK = 614.4/153.6 = 4:1 */
	{172800, 0xad5a, 16, 3}, /* MDCLK/CDCLK = 614.4/172.8 ≈ 3.56, throttle=3 */
	{192000, 0xb6b6, 16, 3}, /* MDCLK/CDCLK = 614.4/192.0 = 3.2,  throttle=3 */
	{211200, 0xdbb6, 16, 2}, /* MDCLK/CDCLK = 614.4/211.2 ≈ 2.91, throttle=2 */
	{230400, 0xeeee, 16, 2}, /* MDCLK/CDCLK = 614.4/230.4 ≈ 2.67, throttle=2 */
	{249600, 0xf7de, 16, 2}, /* MDCLK/CDCLK = 614.4/249.6 ≈ 2.46, throttle=2 */
	{268800, 0xfefe, 16, 2}, /* MDCLK/CDCLK = 614.4/268.8 ≈ 2.29, throttle=2 */
	{288000, 0xfffe, 16, 2}, /* MDCLK/CDCLK = 614.4/288.0 ≈ 2.13, throttle=2 */
	{307200, 0xffff, 16, 1}, /* MDCLK/CDCLK = 614.4/307.2 = 2:1  */
	{326400, 0xffff, 17, 1}, /* MDCLK = VCO = 652.8, CDCLK = 326.4, ratio 2:1 */
	{345600, 0xffff, 18, 1}, {364800, 0xffff, 19, 1}, {384000, 0xffff, 20, 1}, {403200, 0xffff, 21, 1},
	{422400, 0xffff, 22, 1}, {441600, 0xffff, 23, 1}, {460800, 0xffff, 24, 1}, {480000, 0xffff, 25, 1},
	{499200, 0xffff, 26, 1}, {518400, 0xffff, 27, 1}, {537600, 0xffff, 28, 1}, /* MDCLK = VCO = 1075.2, CDCLK = 537.6,
																				  ratio 2:1 */
};

static u32 active_cdclk_pixel_clock_khz = 0;

/**
 * configure_pipe_misc_ptl - Configure a PTL pipe for 8-bpc RGB output
 * @pipe: Display pipe number
 *
 * Return: 0 after programming PIPE_MISC.
 */
static int configure_pipe_misc_ptl(u8 pipe)
{
	u32 reg = PIPE_OFFSET(pipe) + PIPE_MISC;
	u32 val = 0;

	/*
	 * Write PIPE_MISC from scratch rather than RMW.  Earlier sessions (e.g.
	 * HDMI before a DP load on the same pipe) can leave upper bits set —
	 * in particular bit 24 (AllowDbStall, Xe3PtlRegs.h) which is set by
	 * the HDMI C10 PLL init path and not covered by the original clear mask.
	 * Carrying it over to DP causes a blank display even though link training
	 * and pipe-enable both succeed.  Writing from zero is safe: all fields
	 * we don't explicitly set default to disabled/off.
	 */
	val = PIPE_MISC_BPC_8;

	hal_write_reg(reg, val);

	INFO("iegd: PIPE_MISC[%u] configured to 8bpc RGB (0x%x)\n", pipe, val);
	return 0;
}

/**
 * configure_pipe_runtime_controls_ptl - Program PTL pipe runtime controls
 * @pipe: Display pipe number
 * @width: Active mode width in pixels
 * @height: Active mode height in pixels
 * @pxl_clk_khz: Pixel clock in kHz
 * @refresh_rate: Refresh rate in Hz
 * @is_dp: Whether to use DisplayPort mode timings
 *
 * Sets MBUS credits, line time, arbitration, and underrun controls.
 *
 * Return: 0 on success, -EINVAL if the pixel clock is zero.
 */
static int configure_pipe_runtime_controls_ptl(u8 pipe, u32 width, u32 height, u32 pxl_clk_khz, u32 refresh_rate,
											   bool is_dp)
{
	u32 mbus_reg = PIPE_OFFSET(pipe) + PIPE_MBUS_DBOX_CTL;
	u32 chicken_reg = PIPE_OFFSET(pipe) + PIPE_CHICKEN;
	u32 wm_reg = WM_LINETIME(pipe);
	u32 mbus_val = 0;
	u32 chicken_val = 0;
	u32 htotal = 0;
	u32 line_time = 0;

	/*
	 * PIPE_MBUS_DBOX_CTL: build the full register value from scratch.
	 *
	 * The register is gated by the display power domain.  After an IEGD DP
	 * session, rmmod releases PW_A which resets the register to its hardware
	 * default (~0x00000a48) — Status=0, RingStop=0, B2B fields=0.  A plain
	 * RMW that only touches the credit bits would leave Status/RingStop/B2B
	 * at zero, causing the display engine to malfunction (plane writes not
	 * latching, interrupts not arming, watermarks not sticking).
	 *
	 * Always write every field:
	 *   Status=1          — enable the MBUS D-Box
	 *   RingStop=5        — PTL pipe-A ring stop node (GOP-confirmed)
	 *   B2BMax=16         — max back-to-back transactions (i915/GOP: 16)
	 *   B2BDelay=1        — wait cycles after burst limit (i915/GOP: 1)
	 *   RegulateB2B=1     — enable B2B regulation (TGL+ required)
	 *   B=10, I=2, A=8   — display buffer / ATS / arbiter credits
	 */
	mbus_val = PIPE_MBUS_DBOX_STATUS_ENABLE | PIPE_MBUS_DBOX_RING_STOP_ADDR(PIPE_MBUS_DBOX_RING_STOP_PIPE_A) |
			   PIPE_MBUS_DBOX_B2B_MAX(16) | PIPE_MBUS_DBOX_B2B_DELAY(1) | PIPE_MBUS_DBOX_REGULATE_B2B_EN |
			   PIPE_MBUS_DBOX_A_CREDITS_8 | PIPE_MBUS_DBOX_I_CREDITS_2 | PIPE_MBUS_DBOX_B_CREDITS_10;

	hal_write_reg(mbus_reg, mbus_val);

	hal_read_reg(chicken_reg, &chicken_val);

	/*
	 * Underrun recovery: i915 disables this on Display VER 13-29.
	 * On PTL/WCL, the working configuration disables recovery (set the bit).
	 * With recovery enabled, the HW attempts auto-recovery which can mask
	 * the real underrun while still asserting IIR bit 31.
	 */
	chicken_val |= PIPE_CHICKEN_DISABLE_PIPE_UNDERRUN_RECOVERY;

	hal_write_reg(chicken_reg, chicken_val);

	if (!pxl_clk_khz) {
		ERR("iegd: pipe %u: pxl_clk_khz is zero, cannot compute WM_LINETIME\n", pipe);
		return -EINVAL;
	}

	htotal = display_get_htotal(width, height, refresh_rate, is_dp);
	line_time = HSW_LINETIME(WM_LINETIME_CALC(htotal, pxl_clk_khz));

	hal_write_reg(wm_reg, line_time);

	/*
	 * PIPE_ARB_CTL and PIPE_MISC2 are not reset to useful defaults by
	 * hardware power-gating.  When a previous display session power-cycled
	 * the DDI domain (e.g. DP on the same pipe then unloaded), these
	 * registers are cleared to 0.  A value of 0 disables FrameStartDrainDelay
	 * and sets arbitration weights to zero, which causes DBUF starvation and
	 * a corrupted display (vertical colored bands on HDMI, blank frames on
	 * DP reload).  The GOP programs 0x2100080f / 0x00008000 empirically for
	 * all display modes on this platform and our driver must do the same
	 * instead of relying on inheriting the GOP value.
	 *
	 * PIPE_ARB_CTL = 0x2100080f:
	 *   FrameStartDrainDelay = 15 µs
	 *   DsbArbitrationInterval = 2
	 *   RequestVsDataArbitration = 8 (1 streamer per 8 DDB reqs)
	 *   AtsThrottleMax = 8
	 *
	 * PIPE_MISC2 = 0x00008000:
	 *   IpcDemoteReqChunkSize = 8
	 */
	hal_write_reg(PIPE_OFFSET(pipe) + PIPE_ARB_CTL, 0x2100080f);

	hal_write_reg(PIPE_OFFSET(pipe) + PIPE_MISC2, 0x00008000);

	DBG("iegd: Runtime controls pipe %u: MBUS=0x%x CHICKEN=0x%x WM_LINETIME=%u ARB=0x2100080f MISC2=0x8000 "
		"(%ux%u@%u)\n",
		pipe, mbus_val, chicken_val, line_time, width, height, refresh_rate);

	return 0;
}

/**
 * normalize_tiling_ptl - Preserve the requested PTL scanout tiling
 * @tiling: Requested display tiling mode
 *
 * Return: The unchanged tiling mode.
 */
static enum display_tiling normalize_tiling_ptl(enum display_tiling tiling) { return tiling; }

/**
 * configure_cdclk_ptl - Program the Core Display Clock for the requested pixel rate
 * @pixel_clock_khz: Pixel clock of the target display mode in kHz
 *
 * Selects the lowest Xe3LPD CDCLK operating point that satisfies the minimum
 * requirement, then programs the PLL, squash, CTL, and MBUS/DBUF throttle
 * registers:
 *
 *   min_cdclk = ceil(pixel_clock_khz / 2)   [Xe3LPD formula: ppc=2]
 *
 * Register sequence (all applied while the display pipe is disabled):
 *   1. If the PLL ratio needs to change: disable PLL → write new ratio → enable
 *      PLL → wait for lock (up to 1 ms).
 *   2. Write CDCLK_SQUASH_CTL with the new waveform.
 *   3. Write CDCLK_CTL = CDCLK_CTL_MDCLK_PLL_SEL (constant for PTL).
 *   4. Update MBUS_CTL.TranslationThrottleMin (bits [15:13]) to
 *      (MDCLK/CDCLK) - 1.  This controls the mandatory inter-request delay
 *      the ABOX inserts between display address-translation puts; if left at
 *      the GOP boot value (ratio 2:1 = 1) while CDCLK is at a lower squashed
 *      frequency (ratio 3:1 or 4:1), the ABOX over-speeds the DBUF fill path
 *      and causes FIFO underruns.
 *   5. Update DBUF_CTL_S0-S3.MinTrackerStateService (bits [18:16]) to the
 *      same value.
 *
 * Steps 1–3 are skipped if both ratio and waveform already match hardware.
 * Steps 4–5 are always performed to correct any stale GOP-boot values.
 *
 * CDCLK is shared by all pipes, so the highest pixel clock requested since the
 * last display state reset is used; requests above the highest operating
 * point are clamped to it.
 *
 * Return: Always 0; PLL lock or unlock timeouts are reported as warnings.
 */
static int configure_cdclk_ptl(u32 pixel_clock_khz)
{
	static const u32 dbuf_regs[] = {DBUF_CTL_S0, DBUF_CTL_S1, DBUF_CTL_S2, DBUF_CTL_S3};
	const struct ptl_cdclk_entry *entry = NULL;
	unsigned int i = 0;
	u32 effective_pixel_clock_khz = pixel_clock_khz;
	u32 min_cdclk_khz = 0;
	u32 pll_val = 0;
	u32 cur_ratio = 0;
	u32 squash_val = 0;
	u32 cur_waveform = 0;

	if (pixel_clock_khz > active_cdclk_pixel_clock_khz) {
		active_cdclk_pixel_clock_khz = pixel_clock_khz;
	} else if (active_cdclk_pixel_clock_khz) {
		effective_pixel_clock_khz = active_cdclk_pixel_clock_khz;
		DBG("iegd: CDCLK: retaining max active pixel clock %u kHz for request %u kHz\n", active_cdclk_pixel_clock_khz,
			pixel_clock_khz);
	}

	/* Xe3LPD minimum CDCLK: ppc=2 */
	min_cdclk_khz = DIV_ROUND_UP(effective_pixel_clock_khz, 2);

	/* Walk the table and pick the lowest entry that meets the requirement */
	for (i = 0; i < ARRAY_SIZE(ptl_cdclk_table); i++) {
		if (ptl_cdclk_table[i].cdclk_khz >= min_cdclk_khz) {
			entry = &ptl_cdclk_table[i];
			break;
		}
	}

	if (!entry) {
		/* pixel_clock_khz > 537.6 MHz×2 — should never happen with our modes */
		entry = &ptl_cdclk_table[ARRAY_SIZE(ptl_cdclk_table) - 1];
		IEGD_WARN("iegd: CDCLK: pixel clock %u kHz exceeds table; clamping to %u kHz\n", effective_pixel_clock_khz,
				  entry->cdclk_khz);
	}

	INFO("iegd: CDCLK: pixel=%u kHz → min=%u kHz → target=%u kHz (ratio=%u waveform=0x%04x throttle=%u)\n",
		 effective_pixel_clock_khz, min_cdclk_khz, entry->cdclk_khz, (unsigned int)entry->ratio,
		 (unsigned int)entry->waveform, (unsigned int)entry->throttle_min);

	/* Read current PLL state */
	hal_read_reg(CDCLK_PLL_ENABLE, &pll_val);
	cur_ratio = pll_val & CDCLK_PLL_RATIO_MASK;

	/* Read current squash state and compare against the full intended value
	 * (ENABLE + WINDOW_SIZE + waveform), not just the waveform bits.  BIOS/GOP
	 * may leave ENABLE=0 or WINDOW_SIZE≠0xf while the waveform bits match. */
	hal_read_reg(CDCLK_SQUASH_CTL, &squash_val);
	cur_waveform = (u32)REG_FIELD_GET(CDCLK_SQUASH_WAVEFORM_MASK, squash_val);

	if (cur_ratio == entry->ratio &&
		(pll_val & (CDCLK_PLL_PLL_ENABLE | CDCLK_PLL_LOCK)) == (CDCLK_PLL_PLL_ENABLE | CDCLK_PLL_LOCK) &&
		squash_val == CDCLK_SQUASH_CTL_VAL(entry->waveform)) {
		DBG("iegd: CDCLK: PLL/squash already at %u kHz (ratio=%u waveform=0x%04x)\n", entry->cdclk_khz, cur_ratio,
			cur_waveform);
	} else {
		/* PLL ratio change required, or PLL is disabled/unlocked */
		if (cur_ratio != entry->ratio || !(pll_val & (CDCLK_PLL_PLL_ENABLE | CDCLK_PLL_LOCK))) {
			DBG("iegd: CDCLK: PLL ratio %u → %u\n", cur_ratio, (unsigned int)entry->ratio);

			/* Disable PLL */
			hal_write_reg(CDCLK_PLL_ENABLE, 0);
			if (hal_wait_for_clear_reg(CDCLK_PLL_ENABLE, CDCLK_PLL_LOCK, 1000)) {
				IEGD_WARN("iegd: CDCLK: timeout waiting for PLL unlock\n");
			}

			/* Write new ratio and re-enable */
			hal_write_reg(CDCLK_PLL_ENABLE, (u32)entry->ratio);
			hal_write_reg(CDCLK_PLL_ENABLE, (u32)entry->ratio | CDCLK_PLL_PLL_ENABLE);

			if (hal_wait_for_set_reg(CDCLK_PLL_ENABLE, CDCLK_PLL_LOCK, 1000)) {
				IEGD_WARN("iegd: CDCLK: timeout waiting for PLL lock\n");
			}
		}

		/* Write squash waveform */
		squash_val = CDCLK_SQUASH_CTL_VAL(entry->waveform);
		hal_write_reg(CDCLK_SQUASH_CTL, squash_val);

		/* CDCLK_CTL is constant for PTL (no pipe, no decimal, just MDCLK source) */
		hal_write_reg(CDCLK_CTL, CDCLK_CTL_VAL);

		DBG("iegd: CDCLK programmed: PLL=0x%x SQUASH=0x%x CTL=0x%x\n", (u32)((u32)entry->ratio | CDCLK_PLL_PLL_ENABLE),
			squash_val, (u32)(CDCLK_CTL_VAL));
	}

	/*
	 * Always update MBUS_CTL.TranslationThrottleMin and
	 * DBUF_CTL_S*.MinTrackerStateService to match the new MDCLK/CDCLK
	 * ceiling-ratio.  The GOP programs these at boot for its chosen CDCLK
	 * but does not update them when our driver changes CDCLK.  Leaving them
	 * at the GOP boot value (throttle_min=1 for ratio 2:1) when running at
	 * a lower squashed CDCLK (ratio 3:1 or 4:1) causes the ABOX to send
	 * translation puts too fast for the DBUF to service, resulting in FIFO
	 * underruns on all modes mapped to a squash-heavy operating point.
	 */
	{
		u32 mbus_val = 0;
		u32 dbuf_val = 0;

		hal_read_reg(MBUS_CTL, &mbus_val);
		mbus_val = (mbus_val & ~MBUS_CTL_TRANS_THROTTLE_MIN_MASK) | MBUS_CTL_TRANS_THROTTLE_MIN(entry->throttle_min);
		hal_write_reg(MBUS_CTL, mbus_val);

		for (i = 0; i < ARRAY_SIZE(dbuf_regs); i++) {
			hal_read_reg(dbuf_regs[i], &dbuf_val);
			dbuf_val = (dbuf_val & ~DBUF_CTL_MIN_TRACKER_MASK) | DBUF_CTL_MIN_TRACKER(entry->throttle_min);
			hal_write_reg(dbuf_regs[i], dbuf_val);
		}

		DBG("iegd: CDCLK: MBUS_CTL=0x%x; DBUF throttle_min=%u applied to S0-S3\n", mbus_val,
			(unsigned int)entry->throttle_min);
	}

	return 0;
}

/**
 * enable_trans_ddi_func_ptl - Connect a PTL transcoder to a DDI port
 * @iegd_dev: Device context; unused by this backend
 * @pipe: Display pipe and transcoder number
 * @port: DDI port number
 * @lane_count: Number of active lanes (1, 2, or 4)
 * @proto_ops: Protocol operations supplying transcoder mode bits
 * @hsync_positive: Whether horizontal sync polarity is positive
 * @vsync_positive: Whether vertical sync polarity is positive
 *
 * Return: 0 on success, -EINVAL for an unsupported lane count.
 */
static int enable_trans_ddi_func_ptl(struct iegd_device *iegd_dev, u8 pipe, u8 port, u8 lane_count,
									 const struct display_proto_ops *proto_ops, bool hsync_positive,
									 bool vsync_positive)
{
	u32 reg = 0;
	u32 val = 0;
	bool is_hdmi = (proto_ops->panel_type == DISPLAY_PANEL_HDMI);

	UNUSED_VAR(iegd_dev);

	reg = TRANS_OFFSET(pipe) + TRANS_DDI_FUNC_CTL;

	if (lane_count != 1 && lane_count != 2 && lane_count != 4) {
		ERR("iegd: invalid lane_count %u for TRANS_DDI_FUNC_CTL (must be 1, 2, or 4)\n", lane_count);
		return -EINVAL;
	}

	INFO("iegd: Enabling TRANS_DDI_FUNC_CTL for pipe %u → DDI-%c (%s mode, %cH/%cV)\n", pipe, 'A' + port,
		 is_hdmi ? "HDMI" : "DP", hsync_positive ? '+' : '-', vsync_positive ? '+' : '-');

	/*
	 * Bit 31: Enable, [30:27]: DDI Select, [26:24]: Mode,
	 * [20]: BPC, [17:16]: sync polarity, [3:1]: Width.
	 */
	val = (1U << 31) |						 /* Enable */
		  TRANS_DDI_SELECT_FROM_PORT(port) | /* Explicit DDI select encoding */
		  proto_ops->trans_ddi_proto_bits(hsync_positive, vsync_positive) | TRANS_DDI_BPC_8 |
		  TRANS_DDI_PORT_WIDTH(lane_count);

	hal_write_reg(reg, val);

	INFO("iegd: TRANS_DDI_FUNC_CTL enabled (0x%x) - transcoder connected to DDI\n", val);
	return 0;
}

/**
 * enable_ddi_buf_ptl - Enable DDI buffer
 * @iegd_dev: Device context; unused by this backend
 * @port: DDI port number
 * @lane_count: Number of lanes (1, 2, or 4)
 * @proto_ops: Protocol operations supplying buffer width and mode bits
 *
 * Configures DDI buffer width/mode fields and waits for the enable bit to
 * latch in hardware.
 *
 * Return: 0 on success, negative error code on failure
 */
static int enable_ddi_buf_ptl(struct iegd_device *iegd_dev, u8 port, u8 lane_count,
							  const struct display_proto_ops *proto_ops)
{
	u32 reg = 0;
	u32 val = 0;
	u32 port_buf_ctl1 = 0;
	u32 port_buf_ctl1_width = 0;
	u32 port_width = 0;
	int i = 0;
	int ret = 0;
	bool is_hdmi = (proto_ops->panel_type == DISPLAY_PANEL_HDMI);

	UNUSED_VAR(iegd_dev);

	if (port > IEGD_MAX_PORT) {
		ERR("iegd: Invalid DDI port %u\n", (unsigned int)port);
		return -EINVAL;
	}

	if (lane_count != 1 && lane_count != 2 && lane_count != 4) {
		ERR("iegd: Invalid lane count %u for DDI-%c\n", lane_count, 'A' + port);
		return -EINVAL;
	}

	INFO("iegd: Enabling DDI-%c buffer: %u lanes, %s mode\n", 'A' + port, lane_count, is_hdmi ? "HDMI" : "DP");

	/* GOP-equivalent PORT_BUF_CTL1 + DDI_CTL_DE programming */
	hal_read_reg(XELPDP_PORT_BUF_CTL1(port), &port_buf_ctl1);

	port_buf_ctl1 &=
		~(XELPDP_PORT_BUF_CTL1_HDMI_FRL_SHIFTER_ENABLE | XELPDP_PORT_BUF_CTL1_PORT_WIDTH_MASK |
		  XELPDP_PORT_BUF_CTL1_IO_SELECT_MASK | XELPDP_PORT_BUF_CTL1_PHY_MODE_MASK |
		  XELPDP_PORT_BUF_CTL1_DATA_WIDTH_MASK | XELPDP_PORT_BUF_CTL1_PHY_LINK_RATE_MASK | XELPDP_PORT_REVERSAL);

	port_buf_ctl1 |= XELPDP_PORT_BUF_CTL1_IO_SELECT_NON_TBT | XELPDP_PORT_BUF_CTL1_PHY_MODE_CUSTOM_SERDES |
					 XELPDP_PORT_BUF_CTL1_DATA_WIDTH_10BIT | XELPDP_PORT_BUF_CTL1_PHY_LINK_RATE_MSGBUS;

	ret = proto_ops->port_buf_ctl1_width(lane_count, &port_buf_ctl1_width);
	if (ret) {
		ERR("iegd: Invalid lane count %u for DDI-%c PORT_BUF_CTL1\n", lane_count, 'A' + port);
		return ret;
	}
	port_buf_ctl1 |= port_buf_ctl1_width;

	hal_write_reg(XELPDP_PORT_BUF_CTL1(port), port_buf_ctl1);

	reg = DDI_BUF_CTL(port);

	/* Determine port width based on lane count */
	switch (lane_count) {
	case 1:
		port_width = DDI_PORT_WIDTH_1_LANE;
		break;
	case 2:
		port_width = DDI_PORT_WIDTH_2_LANES;
		break;
	case 4:
		port_width = DDI_PORT_WIDTH_4_LANES;
		break;
	default:
		ERR("iegd: Invalid lane count %u\n", lane_count);
		return -EINVAL;
	}

	/*
	 * Step 1: Assert D2D link enable and poll for link state.
	 *
	 * GOP (Xe3/SnpsPhy.c:PtlSnpsPhySetD2DLink) and i915 (mtl_ddi_enable_d2d)
	 * both do this as a separate RMW and poll it to active *before* asserting
	 * DDI_CTL_DE Enable.  The 100 us timeout matches GOP's
	 * PORT_D2D_LINK_STATUS_TIMEOUT_IN_US.
	 */
	hal_read_reg(reg, &val);

	val |= XE2LPD_DDI_BUF_D2D_LINK_ENABLE;
	hal_write_reg(reg, val);

	for (i = 0; i < 100 / 10; i++) {
		hal_read_reg(reg, &val);
		if (val & XE2LPD_DDI_BUF_D2D_LINK_STATE) {
			break;
		}
		oal_udelay(10);
	}

	if (!(val & XE2LPD_DDI_BUF_D2D_LINK_STATE)) {
		ERR("iegd: DDI-%c D2D link state did not assert (DDI_BUF_CTL=0x%x)\n", 'A' + port, val);
		return -ETIMEDOUT;
	}

	/*
	 * Step 2: Configure port width, data width, and enable DDI buffer.
	 *
	 * The D2D link enable bit is already set from step 1; it is preserved
	 * via RMW.  DataWidth = 10-bit is required for both DP (8b/10b) and HDMI;
	 * GOP (PtlSnpsPhyConfigurePortBufCtrl) always programs DATA_WIDTH_10BIT.
	 *
	 * Bit 0 (historically DDI_DP_MODE / DDI_HDMI_MODE on older hardware) is
	 * Reserved in DDI_CTL_DE_XE3_D and must not be touched — neither i915
	 * nor GOP PTL writes it.
	 *
	 * DDI_BUF_TRANS_SELECT (bits[27:24]) is not cleared or written here.
	 * That field existed only on pre-Gen10 hardware (i915 has_buf_trans_select
	 * returns false for DISPLAY_VER >= 10).  On PTL/Xe3 those bits are
	 * Reserved in DDI_CTL_DE (Xe3PtlRegs.h bits[20:27]).  Signal levels are
	 * programmed through the C10/C20 PHY mailbox, not this register.
	 */
	hal_read_reg(reg, &val);

	val &= ~(DDI_PORT_WIDTH_MASK | DDI_BUF_PORT_REVERSAL | DDI_BUF_PORT_DATA_MASK | DDI_BUF_BYPASS_IDLE_STATUS);

	val |= port_width;
	val |= DDI_BUF_PORT_DATA_10BIT;
	val |= DDI_BUF_ENABLE;
	val |= XE2LPD_DDI_BUF_D2D_LINK_ENABLE;
	hal_write_reg(reg, val);

	/* Wait for buffer enable bit to be confirmed */
	for (i = 0; i < DDI_BUF_ENABLE_TIMEOUT_US / 10; i++) {
		hal_read_reg(reg, &val);
		if (val & DDI_BUF_ENABLE) {
			break;
		}
		oal_udelay(10);
	}

	if (!(val & DDI_BUF_ENABLE)) {
		ERR("iegd: DDI-%c buffer failed to enable (DDI_BUF_CTL=0x%x)\n", 'A' + port, val);
		return -ETIMEDOUT;
	}

	if (hal_wait_for_clear_reg(XELPDP_PORT_BUF_CTL1(port), XELPDP_PORT_BUF_PHY_IDLE, 500)) {
		ERR("iegd: DDI-%c PORT_BUF_CTL1 idle did not clear\n", 'A' + port);
		return -ETIMEDOUT;
	}

	INFO("iegd: DDI-%c buffer enabled (DDI_BUF_CTL=0x%x)\n", 'A' + port, val);

	return 0;
}

/**
 * disable_ddi_buf_ptl - Disable DDI buffer
 * @iegd_dev: Device context; unused by this backend
 * @port: DDI port number
 *
 * Clears the DDI buffer enable bit for the selected port.
 */
static void disable_ddi_buf_ptl(struct iegd_device *iegd_dev, u8 port)
{
	u32 reg = 0;
	u32 val = 0;

	UNUSED_VAR(iegd_dev);

	if (port > IEGD_MAX_PORT) {
		ERR("iegd: Invalid DDI port %u\n", (unsigned int)port);
		return;
	}

	INFO("iegd: Disabling DDI-%c buffer\n", 'A' + port);

	reg = DDI_BUF_CTL(port);

	hal_read_reg(reg, &val);

	val &= ~(DDI_BUF_ENABLE | XE2LPD_DDI_BUF_D2D_LINK_ENABLE);

	hal_write_reg(reg, val);

	/*
	 * Poll PORT_BUF_CTL1 PHY_IDLE bit instead of a fixed delay.
	 * GOP (PhyDisablePort, SnpsPhy.c) and i915 (intel_wait_ddi_buf_idle,
	 * DISPLAY_VER >= 14) both poll this bit to confirm the PHY lanes have
	 * fully powered down before the caller proceeds with PLL teardown.
	 */
	if (hal_wait_for_set_reg(XELPDP_PORT_BUF_CTL1(port), XELPDP_PORT_BUF_PHY_IDLE, 500)) {
		IEGD_WARN("iegd: DDI-%c PHY idle timeout on disable\n", 'A' + port);
	}

	INFO("iegd: DDI-%c buffer disabled\n", 'A' + port);
}

/**
 * reset_shared_display_state_ptl - Forget the cached active CDCLK pixel rate
 */
static void reset_shared_display_state_ptl(void) { active_cdclk_pixel_clock_khz = 0; }

/**
 * ddi_buf_ctl_reg_ptl - Locate the PTL DDI buffer control register
 * @port: DDI port number
 *
 * Return: MMIO offset of the port's DDI_BUF_CTL register.
 */
static u32 ddi_buf_ctl_reg_ptl(u8 port) { return DDI_BUF_CTL(port); }

const struct iegd_display_output_ops iegd_display_output_ptl_ops = {
	.configure_pipe_misc = configure_pipe_misc_ptl,
	.configure_pipe_runtime_controls = configure_pipe_runtime_controls_ptl,
	.normalize_tiling = normalize_tiling_ptl,
	.configure_cdclk = configure_cdclk_ptl,
	.enable_trans_ddi_func = enable_trans_ddi_func_ptl,
	.enable_ddi_buf = enable_ddi_buf_ptl,
	.disable_ddi_buf = disable_ddi_buf_ptl,
	.reset_shared_display_state = reset_shared_display_state_ptl,
	.ddi_buf_ctl_reg = ddi_buf_ctl_reg_ptl,
	.plane_wm_num_levels = 6, // Number of plane watermark levels supported
	.has_sagv_wm = true,
};
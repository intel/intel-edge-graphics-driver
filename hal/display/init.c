// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * Display Hardware Initialization
 * Orchestrates the 5-phase display bringup sequence matching xe-avionics
 */
#include "oal.h"
#include "iegd.h"
#include "iegd_ioctl.h"
#include "iegd_display_caps.h"
#include "display/init.h"
#include "display/ops.h"
#include "buffer.h"
#include "vam.h"
#include "idr.h"
#include "ggtt.h"
#include "ppgtt.h"
#include "file_priv.h"
#include "hal.h"
#include "xe_display_regs.h"
#include "display/fb.h"
#include "display/edid.h"

/* Bits per pixel for 8bpc RGB DP output (used for bandwidth and M/N calculations) */
#define DP_DEFAULT_BPP 24

/**
 * display_program_plane_surface - Program plane surface GGTT address
 * @pipe: Pipe number
 * @gpu_addr: GGTT-mapped surface address
 *
 * Writes PLANE_SURF for the target pipe. The value is written with the
 * required 4KB alignment mask expected by hardware.
 *
 * Return: 0 on success, negative error code on failure
 */
int display_program_plane_surface(u8 pipe, u64 gpu_addr)
{
	if (pipe > IEGD_MAX_PIPE) {
		ERR("iegd: Invalid pipe %u\n", (unsigned int)pipe);
		return -EINVAL;
	}

	hal_write_reg(PLANE_SURF(pipe), (u32)(gpu_addr & 0xFFFFF000));

	return 0;
}

/**
 * enable_transcoder_clock - Select DDI clock source for transcoder
 * @pipe: Pipe/transcoder number
 * @port: DDI port number
 *
 * Matches i915 ordering: set TRANS_CLK_SEL before enabling TRANS_DDI_FUNC_CTL.
 *
 * Return: 0 on success, negative on failure
 */
static int enable_transcoder_clock(u8 pipe, u8 port)
{
	u32 reg = 0;
	u32 val = 0;

	if (pipe > IEGD_MAX_PIPE || port > IEGD_MAX_PORT) {
		ERR("iegd: Invalid pipe %u or port %u for TRANS_CLK_SEL\n", (unsigned int)pipe, (unsigned int)port);
		return -EINVAL;
	}

	reg = TRANS_CLK_SEL(pipe);
	val = TGL_TRANS_CLK_SEL_PORT(port);

	hal_write_reg(reg, val);

	INFO("iegd: TRANS_CLK_SEL[%u] set to DDI-%c (0x%x)\n", (unsigned int)pipe, 'A' + port, val);
	return 0;
}

/**
 * disable_transcoder_clock - Clear transcoder clock source
 * @pipe: Pipe/transcoder number
 */
static void disable_transcoder_clock(u8 pipe)
{
	if (pipe > IEGD_MAX_PIPE) {
		ERR("iegd: Invalid pipe %u for TRANS_CLK_SEL disable\n", (unsigned int)pipe);
		return;
	}

	hal_write_reg(TRANS_CLK_SEL(pipe), TGL_TRANS_CLK_SEL_DISABLED);

	INFO("iegd: TRANS_CLK_SEL[%u] cleared\n", (unsigned int)pipe);
}

/**
 * enable_trans_ddi_func - Route transcoder to DDI port and program sync polarity
 * @pipe: Pipe number
 * @port: DDI port number
 * @lane_count: Number of active lanes (1, 2, or 4)
 * @is_hdmi: true for HDMI (always 4 lanes), false for DP
 *
 * Programs TRANS_DDI_FUNC_CTL so the selected transcoder outputs through
 * the requested DDI port in HDMI or DP mode.
 *
 * Return: 0 on success, negative error code on failure
 */
static int enable_trans_ddi_func(u8 pipe, u8 port, u8 lane_count, const struct display_proto_ops *proto_ops,
								 bool hsync_positive, bool vsync_positive)
{
	u32 reg = 0;
	u32 val = 0;
	bool is_hdmi = (proto_ops->panel_type == DISPLAY_PANEL_HDMI);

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

static int configure_pipe_misc(u8 pipe)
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

static int configure_pipe_runtime_controls(u8 pipe, u32 width, u32 height, u32 pxl_clk_khz, u32 refresh_rate,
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

static int disable_legacy_vga_output(void)
{
	u32 val = 0;

	hal_read_reg(VGA_CONTROL, &val);

	val |= VGA_DISPLAY_DISABLE;

	hal_write_reg(VGA_CONTROL, val);

	INFO("iegd: VGA_CONTROL set to 0x%x (legacy VGA disabled)\n", val);
	return 0;
}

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
	u8 ratio;
	u16 waveform;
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
	{153600, 16, 0xaaaa, 3}, /* MDCLK/CDCLK = 614.4/153.6 = 4:1 */
	{172800, 16, 0xad5a, 3}, /* MDCLK/CDCLK = 614.4/172.8 ≈ 3.56, throttle=3 */
	{192000, 16, 0xb6b6, 3}, /* MDCLK/CDCLK = 614.4/192.0 = 3.2,  throttle=3 */
	{211200, 16, 0xdbb6, 2}, /* MDCLK/CDCLK = 614.4/211.2 ≈ 2.91, throttle=2 */
	{230400, 16, 0xeeee, 2}, /* MDCLK/CDCLK = 614.4/230.4 ≈ 2.67, throttle=2 */
	{249600, 16, 0xf7de, 2}, /* MDCLK/CDCLK = 614.4/249.6 ≈ 2.46, throttle=2 */
	{268800, 16, 0xfefe, 2}, /* MDCLK/CDCLK = 614.4/268.8 ≈ 2.29, throttle=2 */
	{288000, 16, 0xfffe, 2}, /* MDCLK/CDCLK = 614.4/288.0 ≈ 2.13, throttle=2 */
	{307200, 16, 0xffff, 1}, /* MDCLK/CDCLK = 614.4/307.2 = 2:1  */
	{326400, 17, 0xffff, 1}, /* MDCLK = VCO = 652.8, CDCLK = 326.4, ratio 2:1 */
	{345600, 18, 0xffff, 1}, {364800, 19, 0xffff, 1}, {384000, 20, 0xffff, 1}, {403200, 21, 0xffff, 1},
	{422400, 22, 0xffff, 1}, {441600, 23, 0xffff, 1}, {460800, 24, 0xffff, 1}, {480000, 25, 0xffff, 1},
	{499200, 26, 0xffff, 1}, {518400, 27, 0xffff, 1}, {537600, 28, 0xffff, 1}, /* MDCLK = VCO = 1075.2, CDCLK = 537.6,
																				  ratio 2:1 */
};

/**
 * configure_cdclk - Program the Core Display Clock for the requested pixel rate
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
 */
static void configure_cdclk(u32 pixel_clock_khz)
{
	static const u32 dbuf_regs[] = {DBUF_CTL_S0, DBUF_CTL_S1, DBUF_CTL_S2, DBUF_CTL_S3};
	const struct ptl_cdclk_entry *entry = NULL;
	unsigned int i = 0;
	u32 min_cdclk_khz = 0;
	u32 pll_val = 0;
	u32 cur_ratio = 0;
	u32 squash_val = 0;
	u32 cur_waveform = 0;
	/* Xe3LPD minimum CDCLK: ppc=2 */
	min_cdclk_khz = DIV_ROUND_UP(pixel_clock_khz, 2);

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
		IEGD_WARN("iegd: CDCLK: pixel clock %u kHz exceeds table; clamping to %u kHz\n", pixel_clock_khz,
				  entry->cdclk_khz);
	}

	INFO("iegd: CDCLK: pixel=%u kHz → min=%u kHz → target=%u kHz (ratio=%u waveform=0x%04x throttle=%u)\n",
		 pixel_clock_khz, min_cdclk_khz, entry->cdclk_khz, (unsigned int)entry->ratio, (unsigned int)entry->waveform,
		 (unsigned int)entry->throttle_min);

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
}

/**
 * enable_ddi_buf - Enable DDI buffer
 * @port: DDI port number
 * @lane_count: Number of lanes (1, 2, or 4)
 * @is_hdmi: true for HDMI, false for DP
 *
 * Configures DDI buffer width/mode fields and waits for the enable bit to
 * latch in hardware.
 *
 * Return: 0 on success, negative error code on failure
 */
int enable_ddi_buf(u8 port, u8 lane_count, const struct display_proto_ops *proto_ops)
{
	u32 reg = 0;
	u32 val = 0;
	u32 port_buf_ctl1 = 0;
	u32 port_buf_ctl1_width = 0;
	u32 port_width = 0;
	int i = 0;
	int ret = 0;
	bool is_hdmi = (proto_ops->panel_type == DISPLAY_PANEL_HDMI);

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
 * disable_ddi_buf - Disable DDI buffer
 * @port: DDI port number
 *
 * Clears the DDI buffer enable bit for the selected port.
 */
void disable_ddi_buf(u8 port)
{
	u32 reg = 0;
	u32 val = 0;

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
 * force_port_phy_p0_active - Force PHY lanes for a port into P0 active state
 * @port: DDI port number
 *
 * Best-effort request to transition both lanes to P0 active. A timeout while
 * waiting for the hardware to consume the update is logged as a warning, but
 * does not cause the function to fail.
 *
 * Return: 0 after issuing the request
 */
static int __maybe_unused force_port_phy_p0_active(u8 port)
{
	u32 reg = XELPDP_PORT_BUF_CTL2(port);
	u32 val = 0;
	u32 update_mask = XELPDP_LANE_POWERDOWN_UPDATE(0) | XELPDP_LANE_POWERDOWN_UPDATE(1);

	hal_read_reg(reg, &val);

	val &= ~(XELPDP_LANE0_POWERDOWN_NEW_STATE_MASK | XELPDP_LANE1_POWERDOWN_NEW_STATE_MASK);
	val |= XELPDP_LANE_POWERDOWN_NEW_STATE(0, XELPDP_P0_STATE_ACTIVE);
	val |= XELPDP_LANE_POWERDOWN_NEW_STATE(1, XELPDP_P0_STATE_ACTIVE);
	val |= update_mask;

	hal_write_reg(reg, val);

	if (hal_wait_for_clear_reg(reg, update_mask, 5000)) {
		IEGD_WARN("iegd: DDI-%c lane power state update to P0 timed out, continuing best-effort\n", 'A' + port);
	}

	hal_read_reg(reg, &val);

	INFO("iegd: DDI-%c lanes forced to P0 active (PORT_BUF_CTL2=0x%x)\n", 'A' + port, val);
	return 0;
}

/**
 * configure_and_enable_plane - Configure plane registers for scanout
 * @pipe: Pipe number (0=A, 1=B, ...)
 * @width: Width in pixels
 * @height: Height in pixels
 * @gpu_addr: GGTT-mapped surface address (DPT base for tiled, FB base for linear)
 * @stride: Framebuffer stride in bytes (already POT-aligned for tiled modes)
 * @tiling: Tiling mode — controls PLANE_STRIDE divisor, PLANE_CTL tiling bits,
 *          watermark strategy, and auxiliary register programming
 * @enable_plane: true to enable plane and trigger PLANE_SURF, false to only
 *                pre-program non-scanout state (deferred first-frame enable)
 *
 * Programs PLANE_STRIDE (in tile-width units for tiled, 64B units for linear),
 * PLANE_SIZE, PLANE_POS, PLANE_OFFSET (tiled only), PLANE_BUF_CFG, watermarks
 * (block-only threshold for tiled WM0 via IGNORE_LINES), PLANE_COLOR_CTL,
 * PLANE_AUX_DIST (zeroed — no CCS), and PLANE_CTL with tiling bits.
 *
 * Return: 0 on success, negative error code on failure
 */
static int configure_and_enable_plane(u8 pipe, u32 width, u32 height, u64 gpu_addr, u32 stride,
									  enum display_tiling tiling, bool is_compressed, bool enable_plane)
{
	u32 plane_size = 0;
	u32 plane_ctl = 0;
	u32 tiling_bits = PLANE_TILING_NONE;
	const struct display_tile_info *tile_info = &display_tile_infos[tiling];
	int ret = 0;

	if (pipe > IEGD_MAX_PIPE) {
		ERR("iegd: Invalid pipe %u\n", (unsigned int)pipe);
		return -EINVAL;
	}

	INFO("iegd: Configuring plane for pipe %u: %ux%u @ GPU addr 0x%llx, tiling=%d, enable=%d\n", pipe, width, height,
		 gpu_addr, tiling, enable_plane ? 1 : 0);

	if (tiling != DISPLAY_TILING_LINEAR) {
		hal_write_reg(PLANE_STRIDE(pipe), stride / tile_info->tile_width_bytes);
	} else {
		hal_write_reg(PLANE_STRIDE(pipe), stride / 64);
	}

	plane_size = ((height - 1) << 16) | (width - 1);
	hal_write_reg(PLANE_SIZE(pipe), plane_size);

	hal_write_reg(PLANE_POS(pipe), 0);

	if (tiling != DISPLAY_TILING_LINEAR) {
		hal_write_reg(PLANE_OFFSET(pipe), 0);
	}

	/*
	 * Program PLANE_BUF_CFG and watermarks before enabling the plane.
	 *
	 * PLANE_BUF_CFG assigns DBUF (display buffer) blocks to the plane.
	 * Without this, the plane has no DBUF allocation and cannot prefetch
	 * pixel data — the display is blank even when all other registers are
	 * correct.  The GOP programs this during its watermark commit; our
	 * driver must do the same explicitly because power cycling the display
	 * domain (power_disable_ddi / power_disable_dbuf) clears it.
	 *
	 * Allocate the full 2048-block DBUF [0..2047] to the single primary
	 * plane.  For watermarks, EN=1 with computed BLOCKS and LINES=1/2
	 * for level-0 and SAGV respectively.  Formula: stride_blocks =
	 * ceil(stride_bytes / 512); wm0 = stride_blocks+2; sagv = 2×wm0-1.
	 * This produces values matching the GOP empirically for 1920×1080.
	 *
	 * For tiled modes (DPT active), WM levels 1-5 must be enabled with
	 * higher latency tolerance to cover DPT page-walk latency and prevent
	 * FIFO underruns.  The GOP for PTL/WCL programs only WM0 (from the
	 * L0 hardware latency register) and SAGV_WM; WM1-5 are left disabled
	 * so the hardware cannot enter LP1-LP5 memory power states during
	 * display activity.  Enabling WM1-5 with incorrect block counts allows
	 * the system to enter deep memory LP states whose exit latency our
	 * buffer cannot cover, causing FIFO underruns.
	 *
	 * Follow the GOP strategy for both linear and tiled modes: program
	 * WM0 and SAGV_WM only.  WM1-5 = 0 (disabled).
	 */
	{
		u32 stride_blocks = DIV_ROUND_UP(stride, 512);
		u32 wm0_blocks = 0;
		u32 sagv_blocks = 0;
		u32 i = 0;
		/* Read hardware memory latency values programmed by PCODE */
		u32 lat_l0l1 = 0;
		u32 lat_sagv = 0;

		hal_read_reg(LATENCY_LP0_LP1, &lat_l0l1);
		hal_read_reg(LATENCY_SAGV, &lat_sagv);
		DBG("iegd: DBUF latency regs: LP0_LP1=0x%08x SAGV=0x%08x "
			"(L0=%u us, L1=%u us, SAGV=%u us)\n",
			lat_l0l1, lat_sagv, (u32)(lat_l0l1 & LATENCY_LP_MASK),
			(u32)((lat_l0l1 >> LATENCY_LP_HI_SHIFT) & LATENCY_LP_MASK), (u32)(lat_sagv & LATENCY_LP_MASK));

		if (tiling == DISPLAY_TILING_LINEAR) {
			/*
			 * Linear mode (no DPT): use the proven working watermarks.
			 * BUF_CFG: full 2048-block allocation (PTL single-pipe).
			 * WM0: stride_blocks + 2, 1 line.
			 * WM1-5: disabled.
			 * SAGV: 2 lines, 2*wm0-1 blocks.
			 */
			wm0_blocks = stride_blocks + 2;
			sagv_blocks = wm0_blocks * 2 - 1;

			hal_write_reg(PLANE_BUF_CFG(pipe),
						  REG_FIELD_PREP(PLANE_BUF_END_MASK, 2047) | REG_FIELD_PREP(PLANE_BUF_START_MASK, 0));

			hal_write_reg(PLANE_WM_0(pipe), PLANE_WM_EN | REG_FIELD_PREP(PLANE_WM_LINES_MASK, 1) |
												REG_FIELD_PREP(PLANE_WM_BLOCKS_MASK, wm0_blocks));

			for (i = 1; i < PLANE_WM_NUM_LEVELS; i++) {
				hal_write_reg(PLANE_WM_N(pipe, i), 0);
			}

			hal_write_reg(PLANE_WM_SAGV_REG(pipe), PLANE_WM_EN | REG_FIELD_PREP(PLANE_WM_LINES_MASK, 2) |
													   REG_FIELD_PREP(PLANE_WM_BLOCKS_MASK, sagv_blocks));

			DBG("iegd: PLANE_BUF_CFG[%u] end=2047 WM0_BLOCKS=%u SAGV_BLOCKS=%u (linear)\n", pipe, wm0_blocks,
				sagv_blocks);
		} else {
			/*
			 * Tiled mode (DPT active): match GOP PTL watermark strategy.
			 * Program only WM0 and SAGV_WM; leave WM1-5 disabled.
			 * This prevents the memory subsystem from entering LP1-LP5
			 * states that have high exit latency our buffer cannot cover.
			 *
			 * WM0 : 4-line conservative threshold (blocks-only via
			 *        IGNORE_LINES) — larger than the GOP's ~1-line WM0
			 *        but equally safe and avoids any timing edge case.
			 * SAGV: same 4-line threshold (conservative; GOP computes
			 *        L0+SAGV latency but we lack pixel-clock here).
			 */
			u32 wm0_lines = 4;

			wm0_blocks = wm0_lines * stride_blocks;
			sagv_blocks = wm0_blocks;

			hal_write_reg(PLANE_BUF_CFG(pipe),
						  REG_FIELD_PREP(PLANE_BUF_END_MASK, 2047) | REG_FIELD_PREP(PLANE_BUF_START_MASK, 0));

			hal_write_reg(PLANE_WM_0(pipe), PLANE_WM_EN | PLANE_WM_IGNORE_LINES |
												REG_FIELD_PREP(PLANE_WM_LINES_MASK, wm0_lines) |
												REG_FIELD_PREP(PLANE_WM_BLOCKS_MASK, wm0_blocks));

			/* WM1-5: disabled — prevents LP1-LP5 power states */
			for (i = 1; i < PLANE_WM_NUM_LEVELS; i++) {
				hal_write_reg(PLANE_WM_N(pipe, i), 0);
			}
			hal_write_reg(PLANE_WM_SAGV_REG(pipe), PLANE_WM_EN | REG_FIELD_PREP(PLANE_WM_LINES_MASK, wm0_lines) |
													   REG_FIELD_PREP(PLANE_WM_BLOCKS_MASK, sagv_blocks));

			DBG("iegd: PLANE_BUF_CFG[%u] end=2047 WM0_BLOCKS=%u WM0_LINES=%u SAGV_BLOCKS=%u (tiled, WM1-5 disabled)\n",
				pipe, wm0_blocks, wm0_lines, sagv_blocks);
		}

		/* Transition watermarks: disable */
		hal_write_reg(PLANE_WM_SAGV_TRANS_REG(pipe), 0);
		hal_write_reg(PLANE_WM_TRANS_REG(pipe), 0);

		/* Cursor watermarks: no cursor plane — disable all levels 0..5 and specials */
		for (i = 0; i < CUR_WM_NUM_LEVELS; i++) {
			hal_write_reg(CUR_WM_N_REG(pipe, i), 0);
		}
		hal_write_reg(CUR_WM_SAGV_REG(pipe), 0);
		hal_write_reg(CUR_WM_SAGV_TRANS_REG(pipe), 0);
		hal_write_reg(CUR_WM_TRANS_REG(pipe), 0);
	}

	/*
	 * PLANE_COLOR_CTL: disable the plane gamma LUT (GLK+).
	 * Without this bit, hardware applies an uninitialized gamma table and
	 * produces a black display.  GOP always sets this bit; it is cleared
	 * by the DDI power domain reset between driver loads.
	 */
	hal_write_reg(PLANE_COLOR_CTL(pipe), PLANE_COLOR_CTL_PLANE_GAMMA_DISABLE);

	/* No aux (CCS/compression) surface — write 0 unconditionally to avoid
	 * inheriting a stale BIOS/previous-driver value in linear mode.
	 */
	hal_write_reg(PLANE_AUX_DIST(pipe), 0);

	switch (tiling) {
	case DISPLAY_TILING_X:
		tiling_bits = PLANE_TILING_X;
		break;
	case DISPLAY_TILING_4:
		tiling_bits = PLANE_TILING_4;
		break;
	default:
		break;
	}

	plane_ctl = PLANE_FORMAT_XRGB8888 | tiling_bits | PLANE_ALLOW_DB_STALL;
	if (is_compressed) {
		/* Flat-CCS scanout: display engine decompresses per PAT COMP_EN. */
		plane_ctl |= PLANE_CTL_RENDER_DECOMPRESSION_ENABLE;
	}
	if (enable_plane) {
		plane_ctl |= PLANE_ENABLE;
	}
	hal_write_reg(PLANE_CTL(pipe), plane_ctl);

	if (enable_plane) {
		/* Surface address triggers plane update when enabling scanout */
		ret = display_program_plane_surface(pipe, gpu_addr);
		if (ret) {
			return ret;
		}
	}

	INFO("iegd: Plane configured: stride=%u, size=0x%x, ctl=0x%x\n", stride, plane_size, plane_ctl);

	return 0;
}

/**
 * init_display_fbinfo - Initialize per-port scanout properties
 * @iegd_dev: IEGD device structure
 * @port: DDI port number
 * @width: Active display width in pixels
 * @height: Active display height in pixels
 *
 * Computes the current scanout layout policy (tiling, aligned stride, aligned
 * height) and stores it in the port configuration.
 */
static int init_display_fbinfo(struct iegd_device *iegd_dev, u8 port, u32 width, u32 height)
{
	const struct display_tile_info *tile_info = NULL;
	enum display_tiling tiling =
		(iegd_fb_tiling < DISPLAY_TILING_MAX) ? (enum display_tiling)iegd_fb_tiling : DISPLAY_TILING_4;
	struct display_scanout_conf *fbinfo = &iegd_dev->port_configs[port].fbinfo;
	u32 stride = width * BYTES_PER_PIXEL;
	u32 aligned_height = height;

	if (!width || !height || width > MAX_WIDTH || height > MAX_HEIGHT || tiling >= DISPLAY_TILING_MAX) {
		ERR("iegd: invalid scanout config at init (width=%u height=%u tiling=%u)\n", width, height, tiling);
		return -EINVAL;
	}

	tile_info = &display_tile_infos[tiling];
	stride = ALIGN(stride, DISPLAY_STRIDE_ALIGN_LINEAR);
	if (tiling != DISPLAY_TILING_LINEAR) {
		u32 num_tiles = DIV_ROUND_UP(stride, tile_info->tile_width_bytes);

		num_tiles = roundup_pow_of_two(max(num_tiles, tile_info->min_tiles));
		stride = num_tiles * tile_info->tile_width_bytes;
	}
	aligned_height = ALIGN(aligned_height, tile_info->tile_height);
	if (stride < width * BYTES_PER_PIXEL || !aligned_height) {
		ERR("iegd: invalid scanout layout at init (width=%u height=%u stride=%u aligned_height=%u)\n", width, height,
			stride, aligned_height);
		return -EINVAL;
	}

	fbinfo->width = width;
	fbinfo->height = aligned_height;
	fbinfo->stride = stride;
	fbinfo->format = 0; /* XRGB8888 */
	fbinfo->tiling = tiling;

	return 0;
}

/**
 * display_plane_enable_for_frame - Configure and enable plane on a specific frame
 * @iegd_dev: IEGD device structure
 * @port: DDI port number
 * @gpu_addr: GGTT-mapped surface address to display immediately
 *
 * Configures the plane for @port from the active mode properties and programs
 * PLANE_SURF to @gpu_addr. Intended for first-scanout enable on the first
 * userspace flip.
 *
 * Caller must hold iegd_dev->display_lock.
 *
 * Return: 0 on success, negative error code on failure
 */
int display_plane_enable_for_frame(struct iegd_device *iegd_dev, u8 port, u64 gpu_addr, bool is_compressed)
{
	struct iegd_display_config *cfg = NULL;
	u32 stride = 0;
	enum display_tiling tiling = DISPLAY_TILING_LINEAR;
	u32 plane_ctl = 0;
	int ret = 0;

	if (port >= MAX_DDI_PORTS) {
		return -EINVAL;
	}

	cfg = &iegd_dev->port_configs[port];
	if (!cfg->initialized || cfg->pipe >= MAX_NUM_PIPES) {
		return -EINVAL;
	}

	stride = cfg->fbinfo.stride;
	tiling = cfg->fbinfo.tiling;

	hal_read_reg(PLANE_CTL(cfg->pipe), &plane_ctl);
	if (plane_ctl & PLANE_ENABLE) {
		/* Plane already programmed on a prior flip.  The compression state
		 * of the scanout BO is a PLANE_CTL attribute (bit 15,
		 * RENDER_DECOMPRESSION_ENABLE) that we only program on first
		 * enable, whereas PAGE_FLIP only rewrites PLANE_SURF.  Flipping
		 * between plain and compressed BOs would leave PLANE_CTL out
		 * of sync with the new surface and corrupt scanout, so refuse
		 * the mismatch here.  Callers must disable the plane (via
		 * display_shutdown_scanout()) before switching compression
		 * modes. */
		bool cur_compressed = (plane_ctl & PLANE_CTL_RENDER_DECOMPRESSION_ENABLE) != 0;
		if (cur_compressed != is_compressed) {
			ERR("iegd: page flip refused: compression state mismatch on pipe %u (plane=%s, buffer=%s)\n",
				(unsigned int)cfg->pipe, cur_compressed ? "compressed" : "plain",
				is_compressed ? "compressed" : "plain");
			return -EINVAL;
		}
		return 0;
	}

	/* Ensure GGTT translations are visible before first enabling scanout. */
	ggtt_invalidate_tlb(&iegd_dev->ggtt);

	ret = configure_and_enable_plane((u8)cfg->pipe, cfg->width, cfg->height, gpu_addr, stride, tiling, is_compressed,
									 true);
	if (ret) {
		ERR("iegd: display_plane_enable_for_frame: failed to enable plane: %d\n", ret);
		return ret;
	}

	INFO("iegd: Plane enabled on first frame for port %u (surf=0x%llx%s)\n", port, gpu_addr,
		 is_compressed ? " flat-CCS" : "");
	return 0;
}

/**
 * disable_plane - Disable plane
 * @pipe: Pipe number
 *
 * Clears the plane enable bit and writes PLANE_SURF to trigger the update.
 */
void disable_plane(u8 pipe)
{
	u32 val = 0;

	if (pipe > IEGD_MAX_PIPE) {
		ERR("iegd: Invalid pipe %u\n", (unsigned int)pipe);
		return;
	}

	INFO("iegd: Disabling plane for pipe %u\n", pipe);

	hal_read_reg(PLANE_CTL(pipe), &val);

	val &= ~PLANE_ENABLE;
	hal_write_reg(PLANE_CTL(pipe), val);

	/* Trigger update */
	hal_write_reg(PLANE_SURF(pipe), 0);

	INFO("iegd: Plane disabled for pipe %u\n", pipe);
}

/*
 * Weak fallbacks for the per-protocol ops accessors.  When a protocol is
 * disabled at build time the Makefile drops its translation unit
 * (hal/display_dp.c / hal/display_hdmi.c), so the strong definition is absent
 * and the linker keeps these NULL-returning stubs.  When the protocol is
 * enabled, the strong definition in the protocol module overrides them.  This
 * keeps build-time protocol selection free of preprocessor conditionals.
 */
const struct display_proto_ops __weak *display_dp_get_ops(void) { return NULL; }

const struct display_proto_ops __weak *display_hdmi_get_ops(void) { return NULL; }

/**
 * display_proto_get_ops - Resolve protocol ops implementation
 * @proto: Requested display protocol
 *
 * Return: Pointer to protocol ops table, or NULL if protocol is disabled
 */
static const struct display_proto_ops *display_proto_get_ops(enum iegd_display_proto proto)
{
	if (iegd_proto_is_dp(proto)) {
		return display_dp_get_ops();
	}

	return display_hdmi_get_ops();
}

/**
 * display_hw_init - Initialize display hardware
 * @iegd_dev: IEGD device structure
 * @width: Display width in pixels
 * @height: Display height in pixels
 * @port: DDI port (0=A, 1=B, etc.)
 * @pipe: Pipe number (0=A, 1=B, 2=C)
 * @proto: display output protocol (IEGD_PROTO_HDMI, IEGD_PROTO_DP, etc.)
 *
 * Executes display bring-up in five phases:
 * power wells, PHY/PLL setup, pipe/transcoder setup, DDI enable, then
 * pipe enable + runtime setup.
 *
 * Active mode properties are initialized during display_hw_init(), while plane
 * programming and scanout remain deferred until the first PAGE_FLIP(handle).
 *
 * In DP mode, PHY/PLL init uses the default link parameters (HBR, 4 lanes).
 * After the DDI buffer is enabled and the PHY lanes reach P0, dp_link_training()
 * queries the sink via DPCD and negotiates the final link_rate and lane_count.
 * M/N/TU registers are then re-programmed with the negotiated parameters.
 *
 * Return: 0 on success, negative error code on failure
 */
int display_hw_init(struct iegd_device *iegd_dev, u32 width, u32 height, u8 port, u8 pipe,
					enum iegd_display_proto proto, u32 preferred_refresh)
{
	const bool is_dp = iegd_proto_is_dp(proto);
	const struct display_proto_ops *proto_ops = NULL;
	int ret = 0;
	bool transcoder_clock_enabled = false;
	struct iegd_edid_info *edid_info = NULL;
	const struct display_mode_info *mode = NULL;
	struct display_mode_info edid_mode = {0};
	bool use_edid_mode = false;
	u32 pxl_clk = 0;
	struct phy_config phy_cfg;
	struct pipe_config pipe_cfg;

	proto_ops = display_proto_get_ops(proto);
	if (!proto_ops) {
		ERR("iegd: Protocol %s has no active ops implementation\n", iegd_proto_name(proto));
		return -EOPNOTSUPP;
	}
	u32 trans_conf_reg = 0;
	u32 pipe_conf = 0;
	int timeout = 0;
	u32 selected_refresh = preferred_refresh;

	INFO("iegd: ========================================\n");
	INFO("iegd: DISPLAY INITIALIZATION\n");
	INFO("iegd: ========================================\n");

	if (port > IEGD_MAX_PORT || pipe > IEGD_MAX_PIPE) {
		ERR("iegd: Invalid port/pipe: %u/%u\n", (unsigned int)port, (unsigned int)pipe);
		return -EINVAL;
	}

	if (!iegd_proto_supported(proto)) {
		ERR("iegd: Protocol %s is disabled in this build (supported: %s)\n", iegd_proto_name(proto),
			iegd_supported_protocols_desc());
		return -EOPNOTSUPP;
	}

	INFO("iegd: Display config: %ux%u, port=%u, pipe=%u, mode=%s\n", width, height, port, pipe, iegd_proto_name(proto));

	/* PHASE 1: Power Wells */
	INFO("iegd: Starting Phase 1: Power Wells\n");

	ret = power_enable_dbuf();
	if (ret) {
		ERR("iegd: Failed to enable DBUF power wells: %d\n", ret);
		return ret;
	}

	ret = power_enable_ddi(port);
	if (ret) {
		ERR("iegd: Failed to enable DDI-%c power well: %d\n", 'A' + port, ret);
		goto cleanup_dbuf;
	}

	/* PHASE 2: PHY & PLL Init */
	INFO("iegd: Starting Phase 2: PHY & PLL Init\n");
	if (proto_ops->teardown_session) {
		proto_ops->teardown_session(iegd_dev, port, pipe);
	}

	/*
	 * If GOP left the DDI buffer enabled on this port (the common case when
	 * taking over from firmware), disable it here so that the later
	 * enable_ddi_buf() call produces a genuine 0→1 rising edge on
	 * DDI_BUF_ENABLE.  The hardware uses that edge to auto-transition the
	 * PHY lanes from their current state to the PowerStateInActive=P0 value
	 * written by intel_cx0_setup_powerdown().  Without the disable, the
	 * RMW in enable_ddi_buf() leaves the bit set and no transition fires,
	 * leaving lanes stuck in P2 with no TX signal.
	 */
	{
		u32 ddi_pre = 0;
		hal_read_reg(DDI_BUF_CTL(port), &ddi_pre);
		if (ddi_pre & DDI_BUF_ENABLE) {
			INFO("iegd: DDI-%c was enabled on entry (GOP handover) — disabling before PHY reset\n", 'A' + port);
			disable_ddi_buf(port);
		}
	}

	/* Read EDID to get native resolution */
	if (0 == width || 0 == height) {
		edid_info = oal_zalloc(sizeof(*edid_info));
		if (!edid_info) {
			ERR("iegd: Failed to allocate EDID info buffer\n");
			ret = -ENOMEM;
			goto cleanup_ddi;
		}

		iegd_edid_init();
		ret = iegd_get_edid(iegd_dev, port, proto_ops, edid_info);
		if (ret) {
			/* Override EDID for monitors with read failures */
			ret = iegd_get_display_info(iegd_dev, edid_info);
			INFO("iegd: Display info read result from monitor.conf result = %d\n", ret);
		}
		if (0 == ret && edid_info->preferred_dtd_valid) {
			ret = edid_dtd_to_mode_info(&edid_info->preferred_dtd, &edid_mode, is_dp);
			if (0 == ret) {
				mode = &edid_mode;
				use_edid_mode = true;
				INFO("iegd: EDID read success and valid DTD detected\n");
			}
		}

		/* Invalid EDID or read failed, fallback to default height and width */
		if (!use_edid_mode) {
			width = 1920; /* Ensure 1920x1080 entry exists in supported mode table */
			height = 1080;
			use_edid_mode = false;
			ERR("iegd: EDID read failed, using fallback resolution %ux%u\n", width, height);
		}
	}

	/*
	 * Look up mode for pixel clock (HDMI) and sync polarity (HDMI and DP).
	 * TRANS_DDI_FUNC_CTL carries +/- sync polarity for both output types:
	 * i915 programs it from DRM_MODE_FLAG_PHSYNC/PVSYNC unconditionally
	 * (intel_ddi.c), and GOP programs it from TimingInfo.HSyncPolarity for
	 * all protocols including DP (LnlDisplay.c).  For DP the pixel clock
	 * from the table is unused (link rate drives timing), but the polarity
	 * field in MSA must match the mode's specification.
	 *
	 * Mode lookup: try the preferred refresh rate first, then fall back
	 * through the standard supported rates (60 Hz, then 30 Hz) so that
	 * e.g. a 4K request with the default 60 Hz preference still finds the
	 * DP 4K@30 entry without the caller needing to know the exact rate.
	 * Warn whenever the preferred rate is not available so the user knows
	 * their insmod refresh= parameter was not honoured exactly.
	 *
	 * If a valid EDID mode was decoded above, use it preferentially and skip
	 * the mode table lookup entirely.
	 */

	if (!use_edid_mode) {
		static const u32 fallbacks[] = {60, 30};
		unsigned int i = 0;

		mode = display_find_mode_info(width, height, preferred_refresh, is_dp);
		if (!mode) {
			for (i = 0; i < ARRAY_SIZE(fallbacks); i++) {
				if (fallbacks[i] == preferred_refresh) {
					continue;
				}
				mode = display_find_mode_info(width, height, fallbacks[i], is_dp);
				if (mode) {
					IEGD_WARN("iegd: No %ux%u@%u mode — falling back to %u Hz\n", width, height, preferred_refresh,
							  fallbacks[i]);
					selected_refresh = fallbacks[i];
					break;
				}
			}
		}
	} else {
		width = edid_mode.width;
		height = edid_mode.height;
		selected_refresh = edid_mode.refresh_rate;
		mode = &edid_mode;
		DBG("iegd: Using EDID-decoded mode: %ux%u, pxl_clk=%u kHz, refresh=%u Hz\n", width, height,
			edid_mode.pixel_clock_khz, selected_refresh);
	}

	if (!mode) {
		ERR("iegd: No supported mode found for %ux%u@%u Hz (%s)\n", width, height, selected_refresh,
			is_dp ? "DP" : "HDMI");
		ret = -EINVAL;
		goto cleanup_ddi;
	}

	ret = proto_ops->validate_mode(mode, width, height, selected_refresh, &pxl_clk);
	if (ret) {
		goto cleanup_ddi;
	}

	phy_cfg.platform = iegd_dev->platform;
	phy_cfg.port = port;
	phy_cfg.lane_count = 4;
	phy_cfg.pxl_clk_khz = pxl_clk;
	phy_cfg.link_rate = 0;
	phy_cfg.is_dp = is_dp;
	phy_cfg.voltage_swing = 0;
	phy_cfg.pre_emphasis = 0;

	if (proto_ops->prepare_phy) {
		proto_ops->prepare_phy(iegd_dev, &phy_cfg, pxl_clk);
	}

	/*
	 * Program CDCLK before any display-engine register writes.  The pipe
	 * is already disabled at this point, so it is safe to change both the
	 * PLL ratio and the squash waveform.  configure_cdclk() selects the
	 * lowest Xe3LPD operating point that satisfies min_cdclk = ceil(pxl/2)
	 * and skips the write entirely if the hardware is already correct.
	 */
	configure_cdclk(pxl_clk);

	ret = phy_init(&phy_cfg);
	if (ret) {
		ERR("iegd: Failed to initialize PHY: %d\n", ret);
		goto cleanup_ddi;
	}

	/* PHASE 3: Pipe/Transcoder Setup */
	INFO("iegd: Starting Phase 3: Pipe/Transcoder Setup\n");

	/*
	 * Sanitize DP-specific transcoder registers before any init.
	 * GOP (or a previous driver session) may have left these set from a
	 * prior DP session on the same pipe.  For HDMI these registers are
	 * never written, so stale values persist and corrupt the output:
	 *   - DP_TP_CTL with ENABLE=1 keeps the DP transport layer active,
	 *     interfering with HDMI transcoder operation on the same pipe.
	 *   - PIPE_DATA/LINK_M1/N1 and TRANS_MSA_MISC carry DP-only config
	 *     that has no meaning in HDMI mode.
	 * For DP these registers are unconditionally overwritten during Phase 3
	 * and link training, so clearing them first is harmless.
	 */
	proto_ops->prepare_session(pipe);

	pipe_cfg.pipe = pipe;
	pipe_cfg.port = port;
	pipe_cfg.width = width;
	pipe_cfg.height = height;
	pipe_cfg.refresh_rate = selected_refresh;
	pipe_cfg.is_dp = is_dp;
	/* Pass EDID mode if available, NULL to trigger table lookup */
	pipe_cfg.mode_info = use_edid_mode ? &edid_mode : NULL;

	ret = setup_pipe_and_transcoder(&pipe_cfg);
	if (ret) {
		ERR("iegd: Failed to setup pipe/transcoder: %d\n", ret);
		goto cleanup_phy;
	}

	/* PHASE 4: DDI Enable (TRANS_DDI_FUNC_CTL before DDI buffer) */
	INFO("iegd: Starting Phase 4: DDI Enable\n");

	ret = enable_transcoder_clock(pipe, port);
	if (ret) {
		ERR("iegd: Failed to program TRANS_CLK_SEL: %d\n", ret);
		goto cleanup_pipe;
	}
	transcoder_clock_enabled = true;

	ret = enable_trans_ddi_func(pipe, port, phy_cfg.lane_count, proto_ops, mode ? mode->hsync_positive : true,
								mode ? mode->vsync_positive : true);
	if (ret) {
		ERR("iegd: Failed to enable TRANS_DDI_FUNC_CTL: %d\n", ret);
		goto cleanup_pipe;
	}

	/*
	 * Per bspec DP enable sequence:
	 * Step 6d: Configure and enable DP_TP_CTL with TPS1 BEFORE enabling
	 *         DDI_CTL_DE (step 6i).  The PHY must be sending TPS1 from the
	 *         moment the DDI buffer opens so the monitor's CDR acquires lock
	 *         immediately.  Sending IDLE then switching to TPS1 is spec-
	 *         incorrect and causes some monitors to misinterpret the idle
	 *         as a trained link, confusing their link state machine.
	 * Step 6g: Configure initial voltage swing before DDI_CTL_DE enable.
	 *         Starting at VS=0/PE=0 puts the PHY in a defined state instead
	 *         of relying on C20 SRAM defaults which may differ from the
	 *         training table values.
	 */
	ret = proto_ops->prepare_link ? proto_ops->prepare_link(iegd_dev, port, pipe, phy_cfg.link_rate) : 0;
	if (ret) {
		ERR("iegd: Failed to prepare DP link training: %d\n", ret);
		goto cleanup_pipe;
	}

	ret = enable_ddi_buf(port, phy_cfg.lane_count, proto_ops);
	if (ret) {
		ERR("iegd: Failed to enable DDI buffer: %d\n", ret);
		goto cleanup_pipe;
	}

	/*
	 * PHY lanes reach P0 automatically on DDI buffer enable — the hardware
	 * uses the PowerStateInActive=P0 value set in PORT_BUF_CTL3 by
	 * intel_cx0_setup_powerdown() during PHY lane reset. GOP never forces
	 * P0 via the PowerdownUpdate mechanism (only P2/disable use it).
	 */

	ret = proto_ops->finish_link ? proto_ops->finish_link(iegd_dev, port, pipe, pxl_clk) : 0;
	if (ret) {
		goto cleanup_ddi_buf;
	}

	/* PHASE 5: Pipe Enable and Runtime Setup (plane/fb deferred) */
	INFO("iegd: Starting Phase 5: Pipe Enable and Runtime Setup (plane/fb deferred)\n");

	trans_conf_reg = TRANS_OFFSET(pipe) + TRANS_CONF;

	ret = configure_pipe_runtime_controls(pipe, width, height, pxl_clk, selected_refresh, is_dp);
	if (ret) {
		goto cleanup_ddi_buf;
	}

	ret = configure_pipe_misc(pipe);
	if (ret) {
		goto cleanup_ddi_buf;
	}

	ret = disable_legacy_vga_output();
	if (ret) {
		goto cleanup_ddi_buf;
	}

	/* GOP writes TRANS_DDI_FUNC_CTL again in the final timing/enable phase */
	ret = enable_trans_ddi_func(pipe, port, phy_cfg.lane_count, proto_ops, mode ? mode->hsync_positive : true,
								mode ? mode->vsync_positive : true);
	if (ret) {
		ERR("iegd: Failed final TRANS_DDI_FUNC_CTL programming: %d\n", ret);
		goto cleanup_ddi_buf;
	}

	hal_read_reg(trans_conf_reg, &pipe_conf);

	pipe_conf |= TRANSCONF_ENABLE;
	hal_write_reg(trans_conf_reg, pipe_conf);

	/* GOP performs a short settle delay after final transcoder enable writes */
	oal_udelay(200);

	/* Wait for pipe state */
	for (timeout = 0; timeout < 100; timeout++) {
		hal_read_reg(trans_conf_reg, &pipe_conf);
		if (pipe_conf & TRANSCONF_STATE_ENABLE) {
			break;
		}
		oal_udelay(1000);
	}

	if (!(pipe_conf & TRANSCONF_STATE_ENABLE)) {
		ERR("iegd: Pipe %u failed to enable (TRANS_CONF=0x%x)\n", pipe, pipe_conf);
		ret = -ETIMEDOUT;
		goto cleanup_ddi_buf;
	}

	INFO("iegd: Pipe %u enabled successfully (PIPE_CONF=0x%x)\n", pipe, pipe_conf);

	/*
	 * Wait for the sink's main-stream receiver to lock after pipe enable.
	 *
	 * DPCD 0x205 bit 0 (PORT_0_IN_SYNC): 1 = sink synchronised to recovered
	 * symbol clock = valid DP stream received = backlight can activate.
	 * 0 = not in sync = monitor will not activate backlight.
	 *
	 * The transcoder must be running (TRANS_CONF active) for this bit to set.
	 * We give the monitor a 500 ms quiet window first — polling AUX during the
	 * monitor's post-pipe-enable init can interfere with its sync acquisition
	 * (observed: ACER B286HK AUX goes unresponsive for ~600 ms on cold wake).
	 * After the quiet window we poll up to 3 s for bit 0 to set.
	 *
	 * Cold-boot recovery: if the monitor was fully powered off before insmod
	 * (indicated by bit 0 = 1 at training time — its boot-default state) it
	 * takes longer than 3 s for its display controller to lock.  In that case
	 * we perform one in-place D3→D0 DPCD soft-reset while keeping the PHY
	 * and DDI hardware live, then retrain and re-enable the pipe.  This
	 * replicates the rmmod+insmod cycle that always recovers the monitor,
	 * but without user intervention.  After the soft-reset the monitor's
	 * display controller is already initialised (it has been on for ~4 s)
	 * and locks immediately on the second pipe-enable.
	 */
	if (proto_ops->wait_sink_sync) {
		oal_msleep(500);
		if (proto_ops->wait_sink_sync(port, 3000) != 0) {
			INFO("iegd: DDI-%c SINK_STATUS not set after 3.5 s — attempting cold-boot recovery\n", 'A' + port);

			/*
			 * Tear down the live pipe/transcoder and DDI buffer so the
			 * monitor sees signal-gone, then issue D3→D0 DPCD to reset
			 * its link state machine to warm-standby.  The PHY and PLL
			 * remain powered throughout — only the transport is cycled.
			 */
			proto_ops->link_teardown(port, pipe);
			disable_pipe_and_transcoder(pipe);
			disable_transcoder_clock(pipe);
			disable_ddi_buf(port);

			oal_msleep(DP_LINK_SETTLE_MS); /* let monitor observe signal-gone */

			/*
			 * Restore: mirror the Phase 4 sequence exactly so that
			 * TRANS_DDI_FUNC_CTL, DP_TP_CTL, PHY signal levels, and
			 * DDI_BUF_CTL are all set in the correct order before
			 * retraining.  disable_pipe_and_transcoder() cleared
			 * TRANS_DDI_FUNC_CTL.ENABLE; omitting the re-enable here
			 * leaves lane 0 without a DDI-transcoder route during
			 * clock-recovery training, causing it to fail to lock.
			 */
			ret = enable_transcoder_clock(pipe, port);
			if (ret) {
				IEGD_WARN("iegd: DDI-%c recovery: transcoder clock failed\n", 'A' + port);
				goto cleanup_phy;
			}
			transcoder_clock_enabled = true;

			ret = enable_trans_ddi_func(pipe, port, phy_cfg.lane_count, proto_ops, mode ? mode->hsync_positive : true,
										mode ? mode->vsync_positive : true);
			if (ret) {
				IEGD_WARN("iegd: DDI-%c recovery: TRANS_DDI_FUNC_CTL failed\n", 'A' + port);
				goto cleanup_phy;
			}

			hal_write_reg(TRANS_OFFSET(pipe) + DP_TP_CTL,
						  DP_TP_CTL_ENABLE | DP_TP_CTL_TPS1 | DP_TP_CTL_SCRAMBLE_DISABLE);
			ret = enable_ddi_buf(port, phy_cfg.lane_count, proto_ops);
			if (ret) {
				IEGD_WARN("iegd: DDI-%c recovery: DDI buf enable failed\n", 'A' + port);
				goto cleanup_phy;
			}

			ret = proto_ops->finish_link ? proto_ops->finish_link(iegd_dev, port, pipe, pxl_clk) : 0;
			if (ret) {
				goto cleanup_ddi_buf;
			}

			/* Re-enable pipe */
			ret = enable_trans_ddi_func(pipe, port, phy_cfg.lane_count, proto_ops, mode ? mode->hsync_positive : true,
										mode ? mode->vsync_positive : true);
			if (ret) {
				IEGD_WARN("iegd: DDI-%c cold-boot recovery: enable_trans_ddi_func failed (%d)\n", 'A' + port, ret);
				goto cleanup_ddi_buf;
			}
			hal_write_reg(TRANS_OFFSET(pipe) + TRANS_MSA_MISC, TRANS_MSA_SYNC_CLK | TRANS_MSA_8_BPC);
			/*
			 * Re-assert NORMAL transport after the pipe re-enable, but
			 * preserve the ENHANCED_FRAME_EN bit that finish_link() just
			 * programmed from the sink's DPCD capability (DPCD 0x002 bit 7).
			 * Unconditionally writing ENABLE|NORMAL drops enhanced framing on
			 * enhanced-frame sinks, which leaves the link out of sync
			 * (backlight off) even though training succeeded.
			 */
			u32 dp_tp_ctl = 0;
			hal_read_reg(TRANS_OFFSET(pipe) + DP_TP_CTL, &dp_tp_ctl);
			hal_write_reg(TRANS_OFFSET(pipe) + DP_TP_CTL,
						  DP_TP_CTL_ENABLE | DP_TP_CTL_NORMAL | (dp_tp_ctl & DP_TP_CTL_ENHANCED_FRAME_EN));
			hal_read_reg(trans_conf_reg, &pipe_conf);
			pipe_conf |= TRANSCONF_ENABLE;
			hal_write_reg(trans_conf_reg, pipe_conf);
			oal_udelay(200);
			for (timeout = 0; timeout < 100; timeout++) {
				hal_read_reg(trans_conf_reg, &pipe_conf);
				if (pipe_conf & TRANSCONF_STATE_ENABLE) {
					break;
				}
				oal_udelay(20);
			}
			if (!(pipe_conf & TRANSCONF_STATE_ENABLE)) {
				IEGD_WARN("iegd: DDI-%c cold-boot recovery: transcoder did not enable (TRANS_CONF=0x%x)\n", 'A' + port,
						  pipe_conf);
				goto cleanup_ddi_buf;
			}
			INFO("iegd: DDI-%c recovery pipe re-enabled (TRANS_CONF=0x%x)\n", 'A' + port, pipe_conf);

			oal_msleep(500);
			if (proto_ops->wait_sink_sync(port, 3000) == 0) {
				INFO("iegd: DDI-%c sink in sync after cold-boot recovery \xe2\x80\x94 backlight should activate\n",
					 'A' + port);
			} else {
				IEGD_WARN("iegd: DDI-%c SINK_STATUS not set after recovery — backlight may not activate\n", 'A' + port);
			}
		}
	} else {
		INFO("iegd: DDI-%c sink in sync (SINK_STATUS bit 0 set) — backlight should activate\n", 'A' + port);
	}

	/*
	 * Keep plane disabled until the first PAGE_FLIP(handle) programs a valid
	 * PLANE_SURF address from a userspace-managed scanout BO.
	 */
	disable_plane(pipe);

	/* Timer disabled - userspace controls framebuffer via mmap
	 * Uncomment to enable kernel test patterns:
	 * elapsed_time = 0;
	 * timer_setup(&pattern_timer, pattern_timer_callback, 0);
	 * mod_timer(&pattern_timer, jiffies + oal_msecs_to_jiffies(pattern_duration));
	 * pr_info("iegd: Pattern switching started\n");
	 */

	iegd_dev->port_configs[port].initialized = true;
	iegd_dev->port_configs[port].width = width;
	iegd_dev->port_configs[port].height = height;
	iegd_dev->port_configs[port].refresh_rate = selected_refresh;
	iegd_dev->port_configs[port].pipe = pipe;
	if (pipe >= MAX_NUM_PIPES) {
		ERR("iegd: invalid pipe %u for fbinfo init\n", pipe);
		ret = -EINVAL;
		iegd_dev->port_configs[port] = (struct iegd_display_config){0};
		goto cleanup_ddi_buf;
	}

	ret = init_display_fbinfo(iegd_dev, port, width, height);
	if (ret) {
		ERR("iegd: failed to initialize scanout info for port %u\n", port);
		iegd_dev->port_configs[port] = (struct iegd_display_config){0};
		goto cleanup_ddi_buf;
	}

	/* Per-pipe display IRQ programming depends on initialized port/pipe state. */
	interrupt_display_postinstall(iegd_dev);

	INFO("iegd: Display initialization complete!\n");
	INFO("iegd: ========================================\n");
	oal_free(edid_info);

	return 0;

cleanup_ddi_buf:
	disable_ddi_buf(port);
cleanup_pipe:
	disable_pipe_and_transcoder(pipe);
	if (transcoder_clock_enabled) {
		disable_transcoder_clock(pipe);
	}
cleanup_phy:
	phy_disable(iegd_dev->platform, port);
cleanup_ddi:
	power_disable_ddi(port);
cleanup_dbuf:
	power_disable_dbuf();
	oal_free(edid_info);
	return ret;
}

/**
 * display_gop_teardown_all - Tear down all GOP-initialized display outputs
 * @iegd_dev: IEGD device structure
 *
 * Performs a blind sweep of every pipe and port to quiesce whatever GOP (or a
 * previous driver instance) left active before the driver programs its own
 * display configuration.  All planes, transcoders, DDI buffers, PHYs, DDI power
 * wells, and DBUF are disabled.  The driver's display init sequence (Phase 1
 * onward) will re-enable only the resources it actually needs.
 *
 * This must be called once, before any display_hw_init() call, so that:
 *   - GOP planes are off before transcoder changes (avoids mid-scanout
 *     reconfiguration and stale-vblank / flip-pending races).
 *   - No leftover GOP transcoder or DDI routing conflicts with Phase 3/4
 *     register programming.
 *   - Multi-display bring-up remains safe: teardown is a single up-front step,
 *     not interleaved with per-display init, so enabling display N can never
 *     accidentally quiesce a display N-1 that was just started.
 */
void display_gop_teardown_all(struct iegd_device *iegd_dev)
{
	u8 pipe = 0;
	u8 port = 0;
	bool any_plane_active = false;

	INFO("iegd: GOP teardown: quiescing all active display outputs\n");

	/*
	 * Phase A: Disable all active planes before touching any transcoder.
	 * A single 34 ms settle after the last plane-off covers one full frame
	 * at the slowest supported refresh rate (30 Hz = 33.3 ms), ensuring
	 * hardware finishes the final scanout on all pipes before we clear the
	 * transcoders.
	 */
	for (pipe = 0; pipe <= IEGD_MAX_PIPE; pipe++) {
		u32 plane_ctl = 0;

		hal_read_reg(PLANE_CTL(pipe), &plane_ctl);
		if (plane_ctl & PLANE_ENABLE) {
			INFO("iegd: GOP teardown: disabling active plane on pipe %c (PLANE_CTL=0x%x)\n", 'A' + pipe, plane_ctl);
			disable_plane(pipe);
			any_plane_active = true;
		}
	}
	if (any_plane_active) {
		oal_msleep(34); /* one full-frame settle at the slowest supported rate (30 Hz = 33.3 ms) */
	}

	/*
	 * Phase B: Disable all transcoders and clear their clock sources.
	 * disable_pipe_and_transcoder() polls TRANSCONF_STATE_ENABLE, so each
	 * call waits for the hardware to actually stop before proceeding.
	 */
	for (pipe = 0; pipe <= IEGD_MAX_PIPE; pipe++) {
		disable_pipe_and_transcoder(pipe);
		disable_transcoder_clock(pipe);
	}

	/*
	 * Phase C: Disable all DDI buffers, then PHYs, then DDI power wells.
	 * This mirrors the teardown order in display_hw_cleanup_port().
	 * Ports that GOP never touched are safe to call: the helpers check
	 * register state and are idempotent when already disabled.
	 */
	for (port = 0; port <= IEGD_MAX_PORT; port++) {
		disable_ddi_buf(port);
		phy_disable(iegd_dev->platform, port);
		power_disable_ddi(port);
	}

	/*
	 * Phase D: Disable DBUF.  display_hw_init() Phase 1 will re-enable it
	 * for the configured outputs; tearing it down here ensures we start from
	 * a known power state rather than inheriting GOP's DBUF slice allocation.
	 */
	power_disable_dbuf();

	INFO("iegd: GOP teardown complete\n");
}

/**
 * display_hw_cleanup_port - Cleanup a specific display port
 * @iegd_dev: IEGD device structure
 * @port: DDI port number
 *
 * Tears down resources for one initialized port in reverse order of bring-up.
 */
void display_hw_cleanup_port(struct iegd_device *iegd_dev, u8 port)
{
	u8 pipe = 0;
	u32 trans_ddi = 0;
	const struct display_proto_ops *proto_ops = NULL;
	struct iegd_buffer *scanout_fb = NULL;
	struct iegd_buffer *prev_fb = NULL;

	if (port >= MAX_DDI_PORTS) {
		ERR("iegd: Invalid port %u\n", port);
		return;
	}

	if (!iegd_dev->port_configs[port].initialized) {
		INFO("iegd: Port %u not initialized, nothing to cleanup\n", port);
		return;
	}

	pipe = iegd_dev->port_configs[port].pipe;
	INFO("iegd: Cleaning up port %u (pipe %u)\n", port, pipe);

	hal_read_reg(TRANS_OFFSET(pipe) + TRANS_DDI_FUNC_CTL, &trans_ddi);
	if ((trans_ddi & TRANS_DDI_MODE_SELECT_MASK) == TRANS_DDI_MODE_SELECT_DP_SST) {
		proto_ops = display_dp_get_ops();
	} else {
		proto_ops = display_hdmi_get_ops();
	}

	/*
	 * Snapshot the tracked scanout buffers under the flip spinlock and
	 * wake any waiters, but defer free_buffer() until after
	 * disable_pipe_and_transcoder(pipe) below has synchronously halted
	 * the pipe -- releasing the GGTT/DPT pages any earlier would race the
	 * display engine still fetching from scanout_fb.
	 */
	if (pipe < MAX_NUM_PIPES) {
		unsigned long irq_flags = 0;
		bool wake_waiters = false;

		/* Drain the deferred release worker before tearing down the slots. */
		oal_cancel_work_sync(&iegd_dev->irq.flip[pipe].put_work);

		oal_spin_lock_irqsave(&iegd_dev->irq.flip[pipe].lock, irq_flags);
		if (iegd_dev->irq.flip[pipe].pending || iegd_dev->irq.flip[pipe].scanout_fb ||
			iegd_dev->irq.flip[pipe].prev_fb) {
			iegd_dev->irq.flip[pipe].pending = false;
			scanout_fb = iegd_dev->irq.flip[pipe].scanout_fb;
			prev_fb = iegd_dev->irq.flip[pipe].prev_fb;
			iegd_dev->irq.flip[pipe].scanout_fb = NULL;
			iegd_dev->irq.flip[pipe].prev_fb = NULL;
			iegd_dev->irq.flip[pipe].completed_seq++;
			irq_disable_pipe_vblank(iegd_dev, pipe);
			wake_waiters = true;
		}
		oal_spin_unlock_irqrestore(&iegd_dev->irq.flip[pipe].lock, irq_flags);
		if (wake_waiters) {
			oal_wake_up_all(&iegd_dev->irq.flip[pipe].wq);
		}
	}

	iegd_dev->port_configs[port] = (struct iegd_display_config){0};

	if (proto_ops && proto_ops->cleanup_port) {
		proto_ops->cleanup_port(port, pipe);
	}

	/* Disable pipe and transcoder (TRANSCONF=0, TRANS_DDI_FUNC_CTL=0) first,
	 * then disable the DDI buffer.  The GOP (PtlDisableTranscoder calls
	 * PtlDisablePort only after TRANSCONF and TRANS_DDI_FUNC_CTL are cleared)
	 * and i915 both disable the transcoder before the DDI buffer.
	 *
	 * disable_pipe_and_transcoder() polls the pipe active bit and returns
	 * only once the pipe has stopped fetching, so it is safe to drop the
	 * scanout_fb/prev_fb references (which may release GGTT/DPT pages)
	 * immediately afterwards. */
	disable_pipe_and_transcoder(pipe);
	if (scanout_fb) {
		free_buffer(scanout_fb);
	}
	if (prev_fb) {
		free_buffer(prev_fb);
	}
	disable_transcoder_clock(pipe);

	/* Disable DDI buffer */
	disable_ddi_buf(port);

	/* Disable PHY */
	phy_disable(iegd_dev->platform, port);

	/* Disable power wells */
	power_disable_ddi(port);

	/* DBUF is shared - don't disable here */

	INFO("iegd: Port %u cleanup complete\n", port);
}

/**
 * display_hw_cleanup - Cleanup all display hardware
 * @iegd_dev: IEGD device structure
 *
 * Cleans up all initialized display ports, then disables shared DBUF power
 * if any port was active.
 */
void display_hw_cleanup(struct iegd_device *iegd_dev)
{
	int i = 0;
	bool any_initialized = false;

	INFO("iegd: Cleaning up all display hardware\n");

	for (i = 0; i < MAX_DDI_PORTS; i++) {
		if (iegd_dev->port_configs[i].initialized) {
			any_initialized = true;
			display_hw_cleanup_port(iegd_dev, i);
		}
	}

	if (any_initialized) {
		/* Disable DBUF after all ports down */
		power_disable_dbuf();
	} else {
		INFO("iegd: No active display to cleanup\n");
	}

	INFO("iegd: Display hardware cleanup complete\n");
}

/**
 * display_hw_get_active_port - Get the first active/initialized display port
 * @iegd_dev: IEGD device structure
 *
 * Scans the display port table and returns the first initialized entry.
 *
 * Return: Pointer to the active display config, NULL if no port is initialized
 */
struct iegd_display_config *display_hw_get_active_port(struct iegd_device *iegd_dev)
{
	int i = 0;

	for (; i < MAX_DDI_PORTS; i++) {
		if (iegd_dev->port_configs[i].initialized) {
			return &iegd_dev->port_configs[i];
		}
	}

	return NULL;
}

// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * Display Pipe and Transcoder Management
 * Handles timing configuration for display output
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "display/init.h"
#include "display/edid.h"
#include "regs/cmn_display_regs.h"

/**
 * struct cvt_timing - CVT timing parameters
 * @htotal: Total horizontal pixels
 * @hactive: Active horizontal pixels
 * @hblank_start: Horizontal blank start
 * @hblank_end: Horizontal blank end
 * @hsync_start: Horizontal sync start
 * @hsync_end: Horizontal sync end
 * @vtotal: Total vertical lines
 * @vactive: Active vertical lines
 * @vblank_start: Vertical blank start
 * @vblank_end: Vertical blank end
 * @vsync_start: Vertical sync start
 * @vsync_end: Vertical sync end
 */
struct cvt_timing
{
	u32 htotal;
	u32 hactive;
	u32 hblank_start;
	u32 hblank_end;
	u32 hsync_start;
	u32 hsync_end;
	u32 vtotal;
	u32 vactive;
	u32 vblank_start;
	u32 vblank_end;
	u32 vsync_start;
	u32 vsync_end;
};

/*
 * Supported fixed timings used by this driver.
 *
 * Source of values:
 * - 640x480@60 and 1024x768@60 follow VESA DMT porch/sync/pixel-clock values.
 * - 1280x720@60 and 1920x1080@60 follow CTA-861/HDMI timings.
 *
 * These values are intentionally explicit (instead of computed) so mode setup,
 * watermark line-time, and PHY programming all use the same canonical numbers.
 */
static const struct display_mode_info g_supported_modes[] = {
	{
		/* VESA DMT 640x480@60 — negative H/V sync (-H/-V) */
		.width = 640,
		.height = 480,
		.refresh_rate = 60,
		.pixel_clock_khz = 25175,
		.h_front_porch = 16,
		.h_sync = 96,
		.h_back_porch = 48,
		.v_front_porch = 10,
		.v_sync = 2,
		.v_back_porch = 33,
		.hsync_positive = false,
		.vsync_positive = false,
		.is_dp_only = false,
	},
	{
		/* VESA DMT 1024x768@60 — negative H/V sync (-H/-V) */
		.width = 1024,
		.height = 768,
		.refresh_rate = 60,
		.pixel_clock_khz = 65000,
		.h_front_porch = 24,
		.h_sync = 136,
		.h_back_porch = 160,
		.v_front_porch = 3,
		.v_sync = 6,
		.v_back_porch = 29,
		.hsync_positive = false,
		.vsync_positive = false,
		.is_dp_only = false,
	},
	{
		/* CTA-861 / HDMI 1280x720p60 — positive H/V sync (+H/+V) */
		.width = 1280,
		.height = 720,
		.refresh_rate = 60,
		.pixel_clock_khz = 74250,
		.h_front_porch = 110,
		.h_sync = 40,
		.h_back_porch = 220,
		.v_front_porch = 5,
		.v_sync = 5,
		.v_back_porch = 20,
		.hsync_positive = true,
		.vsync_positive = true,
		.is_dp_only = false,
	},
	{
		/* CTA-861 / HDMI 1920x1080p60 — positive H/V sync (+H/+V) */
		.width = 1920,
		.height = 1080,
		.refresh_rate = 60,
		.pixel_clock_khz = 148500,
		.h_front_porch = 88,
		.h_sync = 44,
		.h_back_porch = 148,
		.v_front_porch = 4,
		.v_sync = 5,
		.v_back_porch = 36,
		.hsync_positive = true,
		.vsync_positive = true,
		.is_dp_only = false,
	},
	{
		/*
		 * VESA CVT-RB 2560x1440@60 — positive H, negative V sync (+H/-V)
		 * Pixel clock: 241.500 MHz; timings shared for HDMI and DP
		 * (DP: HBR 2.7 Gbps, 4 lanes). Hardware-verified from Xe HDMI and
		 * DDI-A DP traces (xe_ddia_dp_2k_trace_20260526_124652.txt).
		 *   H: 2560 2608 2640 2720  (HFP=48, HS=32, HBP=80)
		 *   V: 1440 1443 1448 1481  (VFP=3,  VS=5,  VBP=33)
		 */
		.width = 2560,
		.height = 1440,
		.refresh_rate = 60,
		.pixel_clock_khz = 241500,
		.h_front_porch = 48,
		.h_sync = 32,
		.h_back_porch = 80,
		.v_front_porch = 3,
		.v_sync = 5,
		.v_back_porch = 33,
		.hsync_positive = true,
		.vsync_positive = false,
		.is_dp_only = false,
	},
	{
		/*
		 * CTA-861 VIC 95 — 3840x2160@30 (+H/+V sync) for HDMI
		 * Pixel clock: 297.000 MHz
		 *   H: 3840 4016 4104 4400  (HFP=176, HS=88,  HBP=296)
		 *   V: 2160 2168 2178 2250  (VFP=8,   VS=10,  VBP=72)
		 * Timings hardware-verified from Xe trace; PLL derived (needs warm-hw test).
		 */
		.width = 3840,
		.height = 2160,
		.refresh_rate = 30,
		.pixel_clock_khz = 297000,
		.h_front_porch = 176,
		.h_sync = 88,
		.h_back_porch = 296,
		.v_front_porch = 8,
		.v_sync = 10,
		.v_back_porch = 72,
		.hsync_positive = true,
		.vsync_positive = true,
		.is_dp_only = false,
	},
	{
		/*
		 * 3840x2160@30 DP — CVT-RB reduced H blanking (htotal=4000).
		 * Hardware-verified from Xe snapshot (Xe_DP_4K.txt):
		 *   TRANS_HTOTAL_A=0x0f9f0eff  TRANS_HSYNC_A=0x0f4f0f2f
		 *   TRANS_VSYNC_A=0x08770872
		 * Pixel clock: 297.000 MHz over HBR2 (5.4 Gbps), 4 lanes.
		 * vtotal=2475 derived: 297,000,000/(4000x30)=2475.
		 *   H: 3840 3888 3920 4000  (HFP=48, HS=32, HBP=80)
		 *   V: 2160 2163 2168 2475  (VFP=3,  VS=5,  VBP=307)
		 * CVT-RB convention: +HSync, -VSync (matches Xe/GOP
		 * TRANS_DDI_FUNC_CTL=0x8a010006).
		 */
		.width = 3840,
		.height = 2160,
		.refresh_rate = 30,
		.pixel_clock_khz = 297000,
		.h_front_porch = 48,
		.h_sync = 32,
		.h_back_porch = 80,
		.v_front_porch = 3,
		.v_sync = 5,
		.v_back_porch = 307,
		.hsync_positive = true,
		.vsync_positive = false,
		.is_dp_only = true,
	},
	{
		/*
		 * 3840x2160@60 DP — CVT-RBv2 reduced blanking (htotal=4000, vtotal=2222).
		 * Hardware-verified from Xe trace (xe_ddia_dp_4k_trace_20260528_073629.txt):
		 *   TRANS_HTOTAL_A=0x0f9f0eff  TRANS_HSYNC_A=0x0f4f0f2f
		 *   TRANS_VSYNC_A =0x08770872  PIPE_SRCSZ=0x0eff086f
		 * Pixel clock: 533.280 MHz over HBR2 (5.4 Gbps), 4 lanes.
		 * vtotal=2222 derived: 533,280,000/(4000×60)=2222.
		 *   H: 3840 3888 3920 4000  (HFP=48, HS=32, HBP=80)
		 *   V: 2160 2163 2168 2222  (VFP=3,  VS=5,  VBP=54)
		 * CVT-RBv2 convention: +HSync, -VSync.
		 * Requires CDCLK >= 267 MHz — configure_cdclk() selects 268.8 MHz
		 * (ratio=16, waveform=0xfefe) from the Xe3LPD frequency table.
		 */
		.width = 3840,
		.height = 2160,
		.refresh_rate = 60,
		.pixel_clock_khz = 533280,
		.h_front_porch = 48,
		.h_sync = 32,
		.h_back_porch = 80,
		.v_front_porch = 3,
		.v_sync = 5,
		.v_back_porch = 54,
		.hsync_positive = true,
		.vsync_positive = false,
		.is_dp_only = true,
	},
};

const struct display_mode_info *display_find_mode_info(u32 width, u32 height, u32 refresh_rate, bool is_dp)
{
	const struct display_mode_info *fallback = NULL;
	int i = 0;

	for (i = 0; i < ARRAY_SIZE(g_supported_modes); i++) {
		const struct display_mode_info *m = &g_supported_modes[i];

		/* Never return a DP-only entry to an HDMI caller */
		if (m->is_dp_only && !is_dp) {
			continue;
		}

		if (m->width != width || m->height != height || m->refresh_rate != refresh_rate) {
			continue;
		}

		/* Exact protocol match — return immediately */
		if (m->is_dp_only == is_dp) {
			return m;
		}

		/* Compatible but not an exact match (e.g. a shared HDMI/VESA
		 * entry seen by a DP lookup) — keep as fallback in case there
		 * is no protocol-specific entry for this resolution. */
		if (!fallback) {
			fallback = m;
		}
	}

	return fallback;
}

/**
 * display_get_htotal - Compute the horizontal total for a given mode
 * @width: Active horizontal pixels
 * @height: Active vertical lines
 * @refresh_rate: Refresh rate in Hz
 * @is_dp: true if the output is DisplayPort (selects DP-specific mode entries)
 *
 * Returns the same htotal that configure_pipe_timing() programs into
 * TRANS_HTOTAL: table entries use their stored blanking values; unknown
 * resolutions use the CVT standard-blanking formula with 8-pixel
 * alignment, matching calculate_cvt_timing().  Callers such as
 * WM_LINETIME must use this value to stay consistent with the hardware
 * state, matching the i915 / GOP principle of deriving linetime from the
 * same htotal that was programmed into the transcoder.
 *
 * Return: horizontal total in pixels
 */
u32 display_get_htotal(u32 width, u32 height, u32 refresh_rate, bool is_dp)
{
	const struct display_mode_info *mode = NULL;
	u32 h_blank = 0;

	mode = display_find_mode_info(width, height, refresh_rate, is_dp);
	if (mode) {
		return mode->width + mode->h_front_porch + mode->h_sync + mode->h_back_porch;
	}

	/* CVT standard blanking: ~18%, rounded up to nearest 8 pixels */
	h_blank = (width * 18) / 100;
	h_blank = (h_blank + 4) & ~7U;
	return width + h_blank;
}

/**
 * calculate_cvt_timing - Calculate CVT timing parameters
 * @config: Pipe configuration containing mode info and display parameters
 * @timing: Output CVT timing parameters
 *
 * Implements simplified CVT (Coordinated Video Timings) algorithm.
 * Based on VESA CVT standard with standard blanking.
 * Uses EDID mode if available in config->mode_info, otherwise looks up in mode table.
 *
 * Return: 0 on success, negative error code on failure
 */
static int calculate_cvt_timing(const struct pipe_config *config, struct cvt_timing *timing)
{
	const struct display_mode_info *mode = NULL;
	u32 h_blank = 0;
	u32 h_front_porch = 0;
	u32 h_sync = 0;
	u32 h_back_porch = 0;
	u32 v_blank = 0;
	u32 v_front_porch = 0;
	u32 v_sync = 0;
	u32 v_back_porch = 0;
	u32 width = 0;
	u32 height = 0;
	u32 refresh_rate = 0;

	if (!config || !timing) {
		ERR("Invalid CVT parameters\n");
		return -EINVAL;
	}

	width = config->width;
	height = config->height;
	refresh_rate = config->refresh_rate;

	if (width == 0 || height == 0 || refresh_rate == 0) {
		ERR("Invalid CVT parameters: %ux%u@%u\n", width, height, refresh_rate);
		return -EINVAL;
	}

	/* Use passed mode (EDID) if available, otherwise look up in mode table */
	mode = config->mode_info ? config->mode_info : display_find_mode_info(width, height, refresh_rate, config->is_dp);
	if (mode) {
		h_front_porch = mode->h_front_porch;
		h_sync = mode->h_sync;
		h_back_porch = mode->h_back_porch;
		v_front_porch = mode->v_front_porch;
		v_sync = mode->v_sync;
		v_back_porch = mode->v_back_porch;
	} else {
		/* Generic CVT calculation for other resolutions */
		h_blank = (width * 18) / 100;
		/* Round to nearest 8 pixels */
		h_blank = (h_blank + 4) & ~7;
		h_sync = h_blank / 8;
		h_back_porch = h_blank / 2;
		h_front_porch = h_blank - h_sync - h_back_porch;

		/* Vertical blanking (standard CVT) */
		if (refresh_rate >= 100) {
			/* High refresh rate - minimal blanking */
			v_front_porch = 3;
			v_sync = 5;
			v_back_porch = 6;
		} else {
			/* Standard refresh rate */
			v_front_porch = 4;
			v_sync = 5;
			v_back_porch = 36;
		}
	}

	/* Calculate totals */
	h_blank = h_front_porch + h_sync + h_back_porch;
	v_blank = v_front_porch + v_sync + v_back_porch;

	/* Fill timing structure */
	timing->hactive = width;
	timing->htotal = width + h_blank;
	timing->hblank_start = width;
	timing->hblank_end = timing->htotal;
	timing->hsync_start = width + h_front_porch;
	timing->hsync_end = timing->hsync_start + h_sync;

	timing->vactive = height;
	timing->vtotal = height + v_blank;
	timing->vblank_start = height;
	timing->vblank_end = timing->vtotal;
	timing->vsync_start = height + v_front_porch;
	timing->vsync_end = timing->vsync_start + v_sync;

	INFO("CVT timing for %ux%u@%uHz: H=%u/%u/%u/%u V=%u/%u/%u/%u\n", width, height, refresh_rate, h_front_porch, h_sync,
		 h_back_porch, timing->htotal, v_front_porch, v_sync, v_back_porch, timing->vtotal);

	return 0;
}

/**
 * wait_for_pipe_state - Wait for pipe enable state
 * @pipe: Pipe number
 * @enabled: True to wait for enabled, false for disabled
 *
 * Return: 0 on success, -ETIMEDOUT on timeout
 */
static int wait_for_pipe_state(u8 pipe, bool enabled)
{
	u32 trans_conf_reg = 0;
	u32 val = 0;
	int i = 0;

	trans_conf_reg = TRANS_OFFSET(pipe) + TRANS_CONF;

	/* Poll for state bit */
	for (i = 0; i < PIPE_ENABLE_TIMEOUT_US / 10; i++) {
		hal_read_reg(trans_conf_reg, &val);

		if (enabled) {
			if (val & TRANSCONF_STATE_ENABLE) {
				return 0;
			}
		} else {
			if (!(val & TRANSCONF_STATE_ENABLE)) {
				return 0;
			}
		}

		oal_udelay(10);
	}

	ERR("Timeout waiting for pipe %u state=%d (TRANSCONF=0x%x)\n", pipe, enabled, val);
	return -ETIMEDOUT;
}

/**
 * configure_pipe_timing - Configure pipe timing registers
 * @config: Pipe configuration
 *
 * Return: 0 on success, negative error code on failure
 */
static int configure_pipe_timing(const struct pipe_config *config)
{
	u32 pipe_base = 0;
	struct cvt_timing timing;
	u32 htotal = 0;
	u32 hblank = 0;
	u32 hsync = 0;
	u32 vtotal = 0;
	u32 vblank = 0;
	u32 vsync = 0;
	u32 srcsz = 0;
	int ret = 0;

	INFO("Configuring pipe %u timing: %ux%u@%uHz\n", config->pipe, config->width, config->height, config->refresh_rate);

	pipe_base = PIPE_OFFSET(config->pipe);

	/* Calculate CVT timing parameters */
	ret = calculate_cvt_timing(config, &timing);
	if (ret) {
		ERR("Failed to calculate CVT timing: %d\n", ret);
		return ret;
	}

	/* Pack timing values for registers (subtract 1 per Intel spec) */
	htotal = (timing.htotal - 1) << 16 | (timing.hactive - 1);
	hblank = (timing.hblank_end - 1) << 16 | (timing.hblank_start - 1);
	hsync = (timing.hsync_end - 1) << 16 | (timing.hsync_start - 1);

	vtotal = (timing.vtotal - 1) << 16 | (timing.vactive - 1);
	vblank = (timing.vblank_end - 1) << 16 | (timing.vblank_start - 1);
	vsync = (timing.vsync_end - 1) << 16 | (timing.vsync_start - 1);

	srcsz = (config->width - 1) << 16 | (config->height - 1);

	/* Disable the pipe scaler before reprogramming timing.
	 * GOP may have left it active (e.g. 1080p→1080p DP→720p).
	 * An active scaler with stale window-size / scale-factor values corrupts output.
	 * PS_CTRL=0 disables the scaler; PS_WIN_SZ=0 clears the stale window.
	 * Only pipes A/B have scaler registers on this platform; use the per-pipe
	 * constants directly to avoid silently addressing the wrong register. */
	if (config->pipe == 0) {
		hal_write_reg(PS_1A_CTRL, 0);
		hal_write_reg(PS_1A_WIN_SZ, 0);
		DBG("Pipe 0 scaler disabled (PS_CTRL=0, PS_WIN_SZ=0)\n");
	} else if (config->pipe == 1) {
		hal_write_reg(PS_1B_CTRL, 0);
		hal_write_reg(PS_1B_WIN_SZ, 0);
		DBG("Pipe 1 scaler disabled (PS_CTRL=0, PS_WIN_SZ=0)\n");
	} else {
		DBG("Pipe %u scaler disable skipped: no scaler registers on this platform\n", config->pipe);
	}

	/* Write pipe timing registers */
	hal_write_reg(pipe_base + PIPE_HTOTAL, htotal);
	hal_write_reg(pipe_base + PIPE_HBLANK, hblank);
	hal_write_reg(pipe_base + PIPE_HSYNC, hsync);
	hal_write_reg(pipe_base + PIPE_VTOTAL, vtotal);
	hal_write_reg(pipe_base + PIPE_VBLANK, vblank);
	hal_write_reg(pipe_base + PIPE_VSYNC, vsync);
	hal_write_reg(pipe_base + PIPE_SRCSZ, srcsz);

	INFO("Pipe timing configured: HTOTAL=0x%x VTOTAL=0x%x SRCSZ=0x%x\n", htotal, vtotal, srcsz);

	return 0;
}

/**
 * configure_transcoder_timing - Configure transcoder timing registers
 * @config: Pipe configuration
 *
 * Return: 0 on success, negative error code on failure
 */
static int configure_transcoder_timing(const struct pipe_config *config)
{
	u32 trans_base = 0;
	struct cvt_timing timing;
	u32 htotal = 0;
	u32 hblank = 0;
	u32 hsync = 0;
	u32 vtotal = 0;
	u32 vblank = 0;
	u32 vsync = 0;
	int ret = 0;

	INFO("Configuring transcoder %u timing\n", config->pipe);

	trans_base = TRANS_OFFSET(config->pipe);

	/* Calculate CVT timing parameters (matches pipe timing) */
	ret = calculate_cvt_timing(config, &timing);
	if (ret) {
		ERR("Failed to calculate CVT timing: %d\n", ret);
		return ret;
	}

	/* Pack timing values for registers */
	htotal = (timing.htotal - 1) << 16 | (timing.hactive - 1);
	hblank = (timing.hblank_end - 1) << 16 | (timing.hblank_start - 1);
	hsync = (timing.hsync_end - 1) << 16 | (timing.hsync_start - 1);

	vtotal = (timing.vtotal - 1) << 16 | (timing.vactive - 1);
	vblank = (timing.vblank_end - 1) << 16 | (timing.vblank_start - 1);
	vsync = (timing.vsync_end - 1) << 16 | (timing.vsync_start - 1);

	/*
	 * Clear any VRR state left by GOP or a prior driver session.
	 * IEGD never uses VRR.  By the time this function runs, the calling
	 * site (display_hw_init) has already called disable_pipe_and_transcoder()
	 * so the transcoder is inactive — zeroing TRANS_VRR_CTL here is a clean
	 * register write, not a mid-stream protocol change that would confuse
	 * the monitor.
	 */
	hal_write_reg(trans_base + TRANS_VRR_CTL, 0);

	/* Write transcoder timing registers */
	hal_write_reg(trans_base + TRANS_HTOTAL, htotal);
	hal_write_reg(trans_base + TRANS_HBLANK, hblank);
	hal_write_reg(trans_base + TRANS_HSYNC, hsync);
	hal_write_reg(trans_base + TRANS_VTOTAL, vtotal);
	hal_write_reg(trans_base + TRANS_VBLANK, vblank);
	hal_write_reg(trans_base + TRANS_VSYNC, vsync);

	INFO("Transcoder timing configured\n");

	return 0;
}

/**
 * setup_pipe_and_transcoder - Configure pipe and transcoder timing
 */
int setup_pipe_and_transcoder(const struct pipe_config *config)
{
	// u32 pipe_base, trans_base;
	// u32 val;
	int ret = 0;

	if (!config) {
		ERR("Invalid pipe config\n");
		return -EINVAL;
	}

	if (config->pipe > IEGD_MAX_PIPE) {
		ERR("Invalid pipe %u\n", (unsigned int)config->pipe);
		return -EINVAL;
	}

	// pipe_base = get_pipe_offset(config->pipe);
	// trans_base = get_trans_offset(config->pipe);

	INFO("Setting up pipe %u and transcoder for DDI-%c: %ux%u@%uHz (%s mode)\n", (unsigned int)config->pipe,
		 'A' + config->port, config->width, config->height, config->refresh_rate, config->is_dp ? "DP" : "HDMI");

	/* TODO: For DP mode, configure MSA (Main Stream Attributes) instead of CVT timing */
	if (config->is_dp) {
		INFO("DP mode: Will use MSA timing (not yet implemented)\n");
	}

	/* Step 1: Configure pipe timing */
	ret = configure_pipe_timing(config);
	if (ret) {
		ERR("Failed to configure pipe timing\n");
		return ret;
	}

	/* Step 2: Configure transcoder timing */
	ret = configure_transcoder_timing(config);
	if (ret) {
		ERR("Failed to configure transcoder timing\n");
		return ret;
	}

	/* Step 3: DO NOT enable pipe/transcoder yet!
	 * TRANS_DDI_FUNC_CTL must be enabled first (Phase 4)
	 * to provide clock source to transcoder. Pipe enable moved to Phase 5.
	 */
	INFO("Pipe and transcoder timing configured (enable deferred to Phase 4/5)\n");

	return 0;
}
void disable_pipe_and_transcoder(u8 pipe)
{
	u32 trans_base = 0;
	u32 val = 0;
	bool pipe_enabled = false;
	bool pipe_active = false;

	trans_base = TRANS_OFFSET(pipe);

	INFO("Disabling pipe %u and transcoder\n", pipe);

	/* Disable transcoder first */
	hal_read_reg(trans_base + TRANS_CONF, &val);
	pipe_enabled = (val & TRANSCONF_ENABLE) != 0;
	pipe_active = (val & TRANSCONF_STATE_ENABLE) != 0;

	if (!pipe_enabled) {
		INFO("iegd: Transcoder for pipe %u is already disabled\n", pipe);
		if (pipe_active) {
			IEGD_WARN("iegd: Disabled transcoder for pipe %u: is still active!\n", pipe);
		} else {
			INFO("iegd: Disabled transcoder for pipe %u: is already inactive\n", pipe);
		}
	} else {
		val &= ~TRANSCONF_ENABLE;
		hal_write_reg(trans_base + TRANS_CONF, val);
	}

	if (pipe_enabled || pipe_active) {
		/* Wait for transcoder/pipe active bit to clear; non-fatal on timeout
		 * (matches i915 intel_wait_for_pipe_off behaviour) -- teardown continues
		 * regardless to avoid leaking resources. */
		if (wait_for_pipe_state(pipe, false)) {
			IEGD_WARN("iegd: pipe %u transcoder state did not clear; continuing teardown\n", pipe);
		} else {
			INFO("iegd: Transcoder for pipe %u disabled successfully\n", pipe);
		}
	}

	/*
	 * Clear TRANS_DDI_FUNC_CTL: zero out ENABLE, DDI_SELECT, and MODE_SELECT.
	 * Both i915 (intel_ddi_disable_transcoder_func) and the GOP
	 * (PtlDisableTranscoder) do this so that the next init gets a genuine
	 * 0→1 rising edge on ENABLE, which the hardware uses to re-latch the
	 * DDI port routing and mode-select fields.  Leaving ENABLE=1 across
	 * rmmod causes the transcoder to silently ignore the re-enable write on
	 * the next insmod, producing a blank display.
	 */
	DBG("iegd: pipe %u: reading TRANS_DDI_FUNC_CTL (0x%x)\n", pipe, trans_base + TRANS_DDI_FUNC_CTL);
	hal_read_reg(trans_base + TRANS_DDI_FUNC_CTL, &val);
	DBG("iegd: pipe %u: TRANS_DDI_FUNC_CTL = 0x%08x\n", pipe, val);
	/*
	 * Only a transcoder whose function is enabled or routed to a DDI needs
	 * this: that is what the rising-edge re-latch on the next init requires.
	 * With ENABLE and DDI_SELECT clear, any leftover MODE_SELECT bits are
	 * meaningless, so there is nothing to write.
	 */
	if (val & (TRANS_DDI_FUNC_ENABLE | TRANS_DDI_SELECT_MASK)) {
		const u32 old_val = val;

		val &= ~(TRANS_DDI_FUNC_ENABLE | TRANS_DDI_SELECT_MASK | TRANS_DDI_MODE_SELECT_MASK);
		DBG("iegd: pipe %u: TRANS_DDI_FUNC_CTL 0x%08x -> 0x%08x\n", pipe, old_val, val);
		hal_write_reg(trans_base + TRANS_DDI_FUNC_CTL, val);
		INFO("iegd: TRANS_DDI_FUNC_CTL routing/enable fields cleared for pipe %u\n", pipe);
	} else {
		INFO("iegd: TRANS_DDI_FUNC_CTL for pipe %u is not enabled or routed; left untouched\n", pipe);
	}

	/*
	 * Clear TRANS_VRR_CTL.  IEGD never uses VRR.  Clearing here ensures
	 * a clean slate; configure_transcoder_timing() also clears it (on an
	 * already-inactive transcoder) as a belt-and-suspenders measure.
	 */
	DBG("iegd: pipe %u: reading TRANS_VRR_CTL (0x%x)\n", pipe, trans_base + TRANS_VRR_CTL);
	hal_read_reg(trans_base + TRANS_VRR_CTL, &val);
	if (val) {
		hal_write_reg(trans_base + TRANS_VRR_CTL, 0);
		INFO("iegd: TRANS_VRR_CTL cleared for pipe %u\n", pipe);
	} else {
		INFO("iegd: TRANS_VRR_CTL for pipe %u is already clear\n", pipe);
	}

	INFO("iegd: Transcoder %u disabled\n", pipe);
}

int edid_dtd_to_mode_info(const struct edid_dtd *dtd, struct display_mode_info *mode_out, bool is_dp)
{
	u32 pixel_clock_khz = 0;
	u32 h_total = 0;
	u32 v_total = 0;

	if (!dtd || !mode_out) {
		return -EINVAL;
	}

	/* Limit max pixel clock to 600 MHz (upto 4K@60Hz) */
	if (dtd->pixel_clock_khz == 0 || dtd->pixel_clock_khz > 600000 || dtd->h_active == 0 || dtd->v_active == 0) {
		return -EINVAL;
	}

	if (dtd->h_blanking < (dtd->h_front_porch + dtd->h_sync_width) ||
		dtd->v_blanking < (dtd->v_front_porch + dtd->v_sync_width)) {
		ERR("iegd: Invalid EDID DTD - blanking values inconsistent\n");
		return -EINVAL;
	}

	memset(mode_out, 0, sizeof(*mode_out));

	mode_out->width = dtd->h_active;
	mode_out->height = dtd->v_active;
	pixel_clock_khz = dtd->pixel_clock_khz;

	/*
	 * 533250 kHz = CTA-861 4K@60 HDMI (VIC 97 variant): some displays report
	 * this as the preferred DTD pixel clock.  The C10 PHY only has a verified
	 * PLL state for 297000 kHz (4K@30), so remap to that and adjust the timing
	 * accordingly.
	 */
	if (!is_dp && (pixel_clock_khz == 533250 || pixel_clock_khz == 594000)) {
		INFO("iegd: EDID pixel clock %u kHz detected for HDMI — remapping to 297000 kHz (4K@30)\n", pixel_clock_khz);
		pixel_clock_khz = 297000;
	}

	/* Extract timing from DTD */
	mode_out->h_front_porch = dtd->h_front_porch;
	mode_out->h_sync = dtd->h_sync_width;
	mode_out->h_back_porch = dtd->h_blanking - dtd->h_front_porch - dtd->h_sync_width;

	mode_out->v_front_porch = dtd->v_front_porch;
	mode_out->v_sync = dtd->v_sync_width;
	mode_out->v_back_porch = dtd->v_blanking - dtd->v_front_porch - dtd->v_sync_width;

	/* Calculate refresh rate */
	h_total = dtd->h_active + dtd->h_blanking;
	v_total = dtd->v_active + dtd->v_blanking;
	if (h_total > 0 && v_total > 0) {
		u64 pclk_hz = (u64)pixel_clock_khz * 1000;
		u32 calculated_refresh = (u32)div_u64(pclk_hz, (u64)h_total * v_total);
		/* Round to nearest standard refresh rates (30 or 60 Hz) currently supported */
		if (calculated_refresh < 45) {
			mode_out->refresh_rate = 30;
		} else {
			mode_out->refresh_rate = 60;
		}

		if (calculated_refresh != mode_out->refresh_rate) {
			DBG("iegd: EDID - Rounded refresh %u Hz -> %u Hz\n", calculated_refresh, mode_out->refresh_rate);
		}
	} else {
		ERR("iegd: Invalid EDID DTD - zero total dimensions\n");
		return -EINVAL;
	}

	if (mode_out->refresh_rate < 24 || mode_out->refresh_rate > 240) {
		ERR("iegd: Invalid EDID DTD - refresh rate %u Hz out of bounds (valid: 24-240 Hz)\n", mode_out->refresh_rate);
		return -EINVAL;
	}

	/* Use Pixel clock from mode table */
	const struct display_mode_info *mode = NULL;
	mode = display_find_mode_info(mode_out->width, mode_out->height, mode_out->refresh_rate, is_dp);
	if (mode) {
		mode_out->pixel_clock_khz = mode->pixel_clock_khz;
	} else {
		ERR("iegd: EDID DTD Pixel clock %u kHz currently not supported\n", pixel_clock_khz);
		return -EINVAL;
	}

	/* Extract sync polarity - only valid for Digital Separate Sync typei, else use mode table */
	if ((dtd->flags & EDID_DTD_FLAG_SYNC_TYPE_MASK) == EDID_DTD_SYNC_TYPE_DIGITAL_SEP) {
		mode_out->hsync_positive = (dtd->flags & EDID_DTD_FLAG_HSYNC_POLARITY) ? true : false;
		mode_out->vsync_positive = (dtd->flags & EDID_DTD_FLAG_VSYNC_POLARITY) ? true : false;
	} else {
		mode_out->hsync_positive = mode->hsync_positive;
		mode_out->vsync_positive = mode->vsync_positive;
	}
	mode_out->is_dp_only = false; /* EDID timing works for both */

	return 0;
}

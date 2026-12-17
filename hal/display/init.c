// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * Display Hardware Initialization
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
#include "cmn_display_regs.h"
#include "display/fb.h"
#include "display/edid.h"
#include "display/output_platform.h"

/* Bits per pixel for 8bpc RGB DP output (used for bandwidth and M/N calculations) */
#define DP_DEFAULT_BPP 24

static bool has_initialized_display_except(struct iegd_device *iegd_dev, u8 port)
{
	int i = 0;

	for (i = 0; i < MAX_DDI_PORTS; i++) {
		if (i != port && iegd_dev->port_configs[i].initialized) {
			return true;
		}
	}

	return false;
}

/*
 * Teardown mirrors the enable order.  Where DDI IO power follows PHY init it is
 * released before the PHY is disabled.  Otherwise the PHY goes first, because
 * releasing the shared PW2 removes power from the CX0 PHY.
 */
static void disable_port_power_and_phy(struct iegd_device *iegd_dev, u8 port, u8 pipe)
{
	bool io_first = power_ddi_io_after_phy(iegd_dev);

	if (!io_first) {
		phy_disable(iegd_dev, port);
	}
	power_disable_ddi(iegd_dev, port, pipe, !has_initialized_display_except(iegd_dev, port));
	if (io_first) {
		phy_disable(iegd_dev, port);
	}
}

static void release_aux(const struct display_proto_ops *proto_ops, struct iegd_device *iegd_dev, u8 port)
{
	if (proto_ops->release_aux) {
		proto_ops->release_aux(iegd_dev, port);
	}
}

static void disable_all_phys(struct iegd_device *iegd_dev)
{
	unsigned int port = 0;

	for (port = 0; port < iegd_dev->platform_desc->num_ddi_ports; port++) {
		phy_disable(iegd_dev, (u8)port);
	}
}

/**
 * display_program_plane_surface - Program plane surface GGTT address
 * @pipe: Pipe number
 * @gpu_addr: GGTT-mapped surface address
 *
 * Writes PLANE_SURF for the target pipe. The value is written with the
 * required 4KB alignment mask expected by hardware.
 *
 */
void display_program_plane_surface(u8 pipe, u64 gpu_addr)
{
	// Currently, we only support plane 0 for each pipe.
	u8 plane = 0;

	hal_write_reg(PLANE_SURF(pipe, plane), (u32)(gpu_addr & 0xFFFFF000));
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
	val = TRANS_CLK_SEL_PORT(port);

	hal_write_reg(reg, val);

	INFO("iegd: TRANS_CLK_SEL[%u] set to DDI-%c (0x%x)\n", (unsigned int)pipe, 'A' + port, val);
	return 0;
}

/**
 * disable_transcoder_clock - Clear a transcoder's clock source
 * @pipe: Pipe/transcoder number
 *
 * Leaves TRANS_CLK_SEL untouched if no port clock is selected.
 */
void disable_transcoder_clock(u8 pipe)
{
	u32 trans_clk = 0;

	if (pipe > IEGD_MAX_PIPE) {
		ERR("iegd: Invalid pipe %u for TRANS_CLK_SEL disable\n", (unsigned int)pipe);
		return;
	}

	hal_read_reg(TRANS_CLK_SEL(pipe), &trans_clk);

	if (trans_clk != 0) {
		hal_write_reg(TRANS_CLK_SEL(pipe), TRANS_CLK_SEL_DISABLED);
		INFO("iegd: TRANS_CLK_SEL[%u] cleared\n", (unsigned int)pipe);
	} else {
		INFO("iegd: TRANS_CLK_SEL[%u] already disabled\n", (unsigned int)pipe);
	}
}

/**
 * ddi_buf_is_enabled - Check if the DDI buffer for a port is enabled
 * @iegd_dev: IEGD device context (used to access platform-specific register mappings)
 * @port: DDI port number
 *
 * Return: true if the DDI buffer is enabled, false otherwise
 */
static bool ddi_buf_is_enabled(struct iegd_device *iegd_dev, u8 port)
{
	const struct iegd_display_output_ops *ops = iegd_dev->platform_desc->display_output_ops;
	u32 val = 0;

	if (port >= iegd_dev->platform_desc->num_ddi_ports) {
		return false;
	}
	hal_read_reg(ops->ddi_buf_ctl_reg(port), &val);
	return val & DDI_BUF_ENABLE;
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
 * @iegd_dev: IEGD device structure
 * @pipe: Pipe number (0=A, 1=B, ...)
 * @width: Width in pixels
 * @height: Height in pixels
 * @gpu_addr: GGTT-mapped surface address (DPT base for tiled, FB base for linear)
 * @stride: Framebuffer stride in bytes (already POT-aligned for tiled modes)
 * @tiling: Tiling mode — controls PLANE_STRIDE divisor, PLANE_CTL tiling bits,
 *          watermark strategy, and auxiliary register programming
 * @dbuf_start: First DBUF block assigned to this plane
 * @dbuf_end: Last DBUF block assigned to this plane
 * @is_compressed: true to set PLANE_CTL render decompression for a flat-CCS
 *                 compressed framebuffer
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
static int configure_and_enable_plane(struct iegd_device *iegd_dev, u8 pipe, u32 width, u32 height, u64 gpu_addr,
									  u32 stride, enum display_tiling tiling, u32 dbuf_start, u32 dbuf_end,
									  bool is_compressed, bool enable_plane)
{
	u32 plane_size = 0;
	u32 plane_ctl = 0;
	u32 tiling_bits = PLANE_TILING_NONE;
	const struct display_tile_info *tile_info = &display_tile_infos[tiling];
	u8 plane = 0; // Currently, we only support plane 0 for each pipe.

	if (pipe > IEGD_MAX_PIPE) {
		ERR("iegd: Invalid pipe %u\n", (unsigned int)pipe);
		return -EINVAL;
	}

	INFO("iegd: Configuring plane for pipe %u: %ux%u @ GPU addr 0x%llx, tiling=%d, enable=%d\n", pipe, width, height,
		 gpu_addr, tiling, enable_plane ? 1 : 0);

	if (tiling != DISPLAY_TILING_LINEAR) {
		hal_write_reg(PLANE_STRIDE(pipe, plane), stride / tile_info->tile_width_bytes);
	} else {
		hal_write_reg(PLANE_STRIDE(pipe, plane), stride / 64);
	}

	plane_size = ((height - 1) << 16) | (width - 1);
	hal_write_reg(PLANE_SIZE(pipe, plane), plane_size);

	hal_write_reg(PLANE_POS(pipe, plane), 0);

	if (tiling != DISPLAY_TILING_LINEAR) {
		hal_write_reg(PLANE_OFFSET(pipe, plane), 0);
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
	 * The caller assigns each active primary plane a non-overlapping DBUF
	 * range. get_pipe_dbuf_range() partitions the platform's usable DBUF
	 * size (&iegd_platform_desc.dbuf_size_blocks). For PTL
	 * watermarks, EN=1 with computed BLOCKS and LINES=1/2 for level-0 and
	 * SAGV respectively. Formula: stride_blocks =
	 * ceil(stride_bytes / 512); wm0 = stride_blocks+2; sagv = 2×wm0-1.
	 * This produces values matching the GOP empirically for 1920×1080.
	 *
	 * For tiled modes, WM levels 1-5 must be enabled with
	 * higher latency tolerance to cover memory latency and prevent
	 * FIFO underruns.  The GOP for PTL/WCL programs only WM0 (from the
	 * L0 hardware latency register) and SAGV_WM; WM1-5 are left disabled
	 * so the hardware cannot enter LP1-LP5 memory power states during
	 * display activity.  Enabling WM1-5 with incorrect block counts allows
	 * the system to enter deep memory LP states whose exit latency our
	 * buffer cannot cover, causing FIFO underruns.
	 *
	 * Follow the GOP strategy for PTL in both linear and tiled modes:
	 * program WM0 and SAGV_WM only. Platforms without a SAGV watermark
	 * register (has_sagv_wm == false) leave SAGV programming disabled and
	 * keep their higher levels clear.
	 */
	{
		u32 stride_blocks = DIV_ROUND_UP(stride, 512);
		u32 wm0_blocks = 0;
		u32 sagv_blocks = 0;
		u32 i = 0;
		bool has_sagv_wm = iegd_dev->platform_desc->display_output_ops->has_sagv_wm;
		/* Read hardware memory latency values programmed by PCODE */
		u32 lat_l0l1 = 0;
		u32 lat_sagv = 0;

		hal_read_reg(LATENCY_LP0_LP1, &lat_l0l1);
		if (has_sagv_wm) {
			hal_read_reg(LATENCY_SAGV, &lat_sagv);
		}
		DBG("iegd: DBUF latency regs: LP0_LP1=0x%08x SAGV=0x%08x "
			"(L0=%u us, L1=%u us, SAGV=%u us)\n",
			lat_l0l1, lat_sagv, (u32)(lat_l0l1 & LATENCY_LP_MASK),
			(u32)((lat_l0l1 >> LATENCY_LP_HI_SHIFT) & LATENCY_LP_MASK), (u32)(lat_sagv & LATENCY_LP_MASK));

		if (tiling == DISPLAY_TILING_LINEAR) {
			/*
			 * Linear mode (no DPT): use the proven working watermarks.
			 * BUF_CFG: caller-provided per-pipe allocation.
			 * WM0: stride_blocks + 2, 1 line.
			 * WM1-5: disabled.
			 * SAGV: 2 lines, 2*wm0-1 blocks.
			 */
			wm0_blocks = stride_blocks + 2;
			if (has_sagv_wm) {
				sagv_blocks = (wm0_blocks * 2) - 1;
			}

			hal_write_reg(PLANE_BUF_CFG(pipe), REG_FIELD_PREP(PLANE_BUF_END_MASK, dbuf_end) |
												   REG_FIELD_PREP(PLANE_BUF_START_MASK, dbuf_start));

			hal_write_reg(PLANE_WM_0(pipe, plane), PLANE_WM_EN | REG_FIELD_PREP(PLANE_WM_LINES_MASK, 1) |
													   REG_FIELD_PREP(PLANE_WM_BLOCKS_MASK, wm0_blocks));

			for (i = 1; i < iegd_dev->platform_desc->display_output_ops->plane_wm_num_levels; i++) {
				hal_write_reg(PLANE_WM_N(pipe, plane, i), 0);
			}

			if (has_sagv_wm) {
				hal_write_reg(PLANE_WM_SAGV(pipe, plane), PLANE_WM_EN | REG_FIELD_PREP(PLANE_WM_LINES_MASK, 2) |
															  REG_FIELD_PREP(PLANE_WM_BLOCKS_MASK, sagv_blocks));
			}

			DBG("iegd: PLANE_BUF_CFG[%u] start=%u end=%u WM0_BLOCKS=%u SAGV_BLOCKS=%u (linear)\n", pipe, dbuf_start,
				dbuf_end, wm0_blocks, sagv_blocks);
		} else {
			/*
			 * Tiled mode (DPT active): match GOP PTL watermark strategy.
			 * Program WM0 and, on platforms with a distinct SAGV register,
			 * SAGV_WM; leave higher levels disabled.
			 * This prevents the memory subsystem from entering LP1-LP5
			 * states that have high exit latency our buffer cannot cover.
			 *
			 * WM0 : 4-line conservative threshold (blocks-only via
			 *        IGNORE_LINES) — larger than the GOP's ~1-line WM0
			 *        but equally safe and avoids any timing edge case.
			 * SAGV: same 4-line threshold when supported (conservative;
			 *        GOP computes L0+SAGV latency but we lack pixel-clock).
			 */
			u32 wm0_lines = 4;

			wm0_blocks = wm0_lines * stride_blocks;
			if (has_sagv_wm) {
				sagv_blocks = wm0_blocks;
			}

			hal_write_reg(PLANE_BUF_CFG(pipe), REG_FIELD_PREP(PLANE_BUF_END_MASK, dbuf_end) |
												   REG_FIELD_PREP(PLANE_BUF_START_MASK, dbuf_start));

			hal_write_reg(PLANE_WM_0(pipe, plane), PLANE_WM_EN | PLANE_WM_IGNORE_LINES |
													   REG_FIELD_PREP(PLANE_WM_LINES_MASK, wm0_lines) |
													   REG_FIELD_PREP(PLANE_WM_BLOCKS_MASK, wm0_blocks));

			/* WM1-5: disabled — prevents LP1-LP5 power states */
			for (i = 1; i < iegd_dev->platform_desc->display_output_ops->plane_wm_num_levels; i++) {
				hal_write_reg(PLANE_WM_N(pipe, plane, i), 0);
			}
			if (has_sagv_wm) {
				hal_write_reg(PLANE_WM_SAGV(pipe, plane), PLANE_WM_EN | REG_FIELD_PREP(PLANE_WM_LINES_MASK, wm0_lines) |
															  REG_FIELD_PREP(PLANE_WM_BLOCKS_MASK, sagv_blocks));
			}

			DBG("iegd: PLANE_BUF_CFG[%u] start=%u end=%u WM0_BLOCKS=%u WM0_LINES=%u SAGV_BLOCKS=%u (tiled, WM1-5 "
				"disabled)\n",
				pipe, dbuf_start, dbuf_end, wm0_blocks, wm0_lines, sagv_blocks);
		}

		/* Transition watermarks: disable */
		if (has_sagv_wm) {
			hal_write_reg(PLANE_WM_SAGV_TRANS(pipe, plane), 0);
		}
		hal_write_reg(PLANE_WM_TRANS(pipe, plane), 0);

		/* Cursor watermarks: no cursor plane — disable all levels 0..5 and specials */
		for (i = 0; i < iegd_dev->platform_desc->display_output_ops->plane_wm_num_levels; i++) {
			hal_write_reg(CUR_WM_N(pipe, i), 0);
		}
		if (has_sagv_wm) {
			hal_write_reg(CUR_WM_SAGV(pipe), 0);
			hal_write_reg(CUR_WM_SAGV_TRANS(pipe), 0);
		}
		hal_write_reg(CUR_WM_TRANS(pipe), 0);
	}

	/*
	 * PLANE_COLOR_CTL: disable the plane gamma LUT (GLK+).
	 * Without this bit, hardware applies an uninitialized gamma table and
	 * produces a black display.  GOP always sets this bit; it is cleared
	 * by the DDI power domain reset between driver loads.
	 */
	hal_write_reg(PLANE_COLOR_CTL(pipe, plane), PLANE_COLOR_CTL_PLANE_GAMMA_DISABLE);

	/* No aux (CCS/compression) surface — write 0 unconditionally to avoid
	 * inheriting a stale BIOS/previous-driver value in linear mode.
	 */
	hal_write_reg(PLANE_AUX_DIST(pipe, plane), 0);

	switch (tiling) {
	case DISPLAY_TILING_X:
		tiling_bits = PLANE_TILING_X;
		break;
#if IEGD_ENABLE_PTL
	case DISPLAY_TILING_4:
		tiling_bits = PLANE_TILING_4;
		break;
#endif
#if IEGD_ENABLE_TGL
	case DISPLAY_TILING_Y:
		tiling_bits = PLANE_TILING_Y;
		break;
#endif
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
	hal_write_reg(PLANE_CTL(pipe, plane), plane_ctl);

	if (enable_plane) {
		/* Surface address triggers plane update when enabling scanout */
		display_program_plane_surface(pipe, gpu_addr);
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
	u32 caps = iegd_dev->platform_desc->caps;
	enum display_tiling tiling = DISPLAY_TILING_LINEAR;
	struct display_scanout_conf *fbinfo = &iegd_dev->port_configs[port].fbinfo;
	u32 stride = width * BYTES_PER_PIXEL;
	u32 aligned_height = height;

	if (iegd_fb_tiling == IEGD_FB_TILING_AUTO) {
		tiling = (enum display_tiling)iegd_caps_default_tiling(caps);
	} else if (iegd_caps_validate_tiling(caps, iegd_fb_tiling)) {
		tiling = (enum display_tiling)iegd_fb_tiling;
	} else {
		tiling = (enum display_tiling)iegd_caps_default_tiling(caps);
		INFO("iegd: fb_tiling=%u unsupported on this platform; using default scanout tiling %u\n", iegd_fb_tiling,
			 tiling);
	}

	if (!width || !height || width > MAX_WIDTH || height > MAX_HEIGHT || tiling >= DISPLAY_TILING_MAX) {
		ERR("iegd: invalid scanout config at init (width=%u height=%u tiling=%u)\n", width, height, tiling);
		return -EINVAL;
	}

	tile_info = &display_tile_infos[tiling];
	stride = ALIGN(stride, DISPLAY_STRIDE_ALIGN_LINEAR);
	if (tiling != DISPLAY_TILING_LINEAR) {
		if (!(caps & IEGD_CAP_FLAT_CCS)) {
			/* Parts without flat-CCS (TGL) have no DPT: tiled scanout is
			 * tile-width aligned with no POT remap (POT is a DPT requirement). */
			stride = ALIGN(stride, tile_info->tile_width_bytes);
		} else {
			u32 num_tiles = DIV_ROUND_UP(stride, tile_info->tile_width_bytes);

			num_tiles = roundup_pow_of_two(max(num_tiles, tile_info->min_tiles));
			stride = num_tiles * tile_info->tile_width_bytes;
		}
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

static void get_pipe_dbuf_range(struct iegd_device *iegd_dev, u8 pipe, u32 *dbuf_start, u32 *dbuf_end)
{
	bool active_pipes[MAX_NUM_PIPES] = {false};
	u32 active_count = 0;
	u32 pipe_index = 0;
	u32 blocks_per_pipe = 0;
	int port = 0;
	int active_pipe = 0;
	u32 total_blocks = iegd_dev->platform_desc->dbuf_size_blocks;

	*dbuf_start = 0;
	*dbuf_end = total_blocks - 1;

	for (port = 0; port < MAX_DDI_PORTS; port++) {
		struct iegd_display_config *cfg = &iegd_dev->port_configs[port];

		if (cfg->initialized && cfg->pipe < MAX_NUM_PIPES) {
			active_pipes[cfg->pipe] = true;
		}
	}

	for (active_pipe = 0; active_pipe < MAX_NUM_PIPES; active_pipe++) {
		if (!active_pipes[active_pipe]) {
			continue;
		}
		if (active_pipe < pipe) {
			pipe_index++;
		}
		active_count++;
	}

	if (!active_count || pipe >= MAX_NUM_PIPES || !active_pipes[pipe]) {
		IEGD_WARN("iegd: pipe %u has no DBUF partition context, using full DBUF range\n", pipe);
		return;
	}

	blocks_per_pipe = total_blocks / active_count;
	*dbuf_start = pipe_index * blocks_per_pipe;
	if (pipe_index == active_count - 1) {
		*dbuf_end = total_blocks - 1;
	} else {
		*dbuf_end = *dbuf_start + blocks_per_pipe - 1;
	}
}

/**
 * display_plane_check_compression - Check whether scanout compression matches
 * @pipe: display pipe
 * @is_compressed: compression state requested by the scanout buffer
 *
 * Checks the currently programmed plane without changing hardware state.
 *
 * Return: 0 when the compression state is compatible, negative error otherwise
 */
int display_plane_check_compression(u8 pipe, bool is_compressed)
{
	u32 plane_ctl = 0;
	bool cur_compressed = false;
	u8 plane = 0; // Currently, we only support plane 0 for each pipe.

	if (pipe >= MAX_NUM_PIPES) {
		return -EINVAL;
	}

	hal_read_reg(PLANE_CTL(pipe, plane), &plane_ctl);
	if (!(plane_ctl & PLANE_ENABLE)) {
		return 0;
	}

	cur_compressed = (plane_ctl & PLANE_CTL_RENDER_DECOMPRESSION_ENABLE) != 0;
	if (cur_compressed != is_compressed) {
		ERR("iegd: page flip refused: compression state mismatch on pipe %u (plane=%s, buffer=%s)\n",
			(unsigned int)pipe, cur_compressed ? "compressed" : "plain", is_compressed ? "compressed" : "plain");
		return -EINVAL;
	}

	return 0;
}

/**
 * display_plane_enable_for_frame - Configure and enable plane on a specific frame
 * @iegd_dev: IEGD device structure
 * @port: DDI port number
 * @gpu_addr: GGTT-mapped surface address to display immediately
 * @is_compressed: Whether the surface requires render decompression
 *
 * Configures the plane for @port from the active mode properties and programs
 * PLANE_SURF to @gpu_addr. Intended for first-scanout enable on the first
 * userspace flip. For an already enabled plane, validates compression without
 * reprogramming it. Flushes pending GGTT translations in both cases; on flush
 * failure, returns an error before enabling the plane or allowing the flip.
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
	u32 dbuf_start = 0;
	u32 dbuf_end = 0;
	int ret = 0;
	u8 plane = 0; // Currently, we only support plane 0 for each pipe.

	if (port >= MAX_DDI_PORTS) {
		return -EINVAL;
	}

	cfg = &iegd_dev->port_configs[port];
	if (!cfg->initialized || cfg->pipe >= MAX_NUM_PIPES) {
		return -EINVAL;
	}

	stride = cfg->fbinfo.stride;
	tiling = cfg->fbinfo.tiling;

	ret = display_plane_check_compression((u8)cfg->pipe, is_compressed);
	if (ret) {
		return ret;
	}

	/* Flush new mappings before first scanout or a flip on an enabled plane. */
	ret = ggtt_invalidate_tlb(&iegd_dev->ggtt);
	if (ret) {
		return ret;
	}

	hal_read_reg(PLANE_CTL(cfg->pipe, plane), &plane_ctl);
	if (plane_ctl & PLANE_ENABLE) {
		/* Plane already programmed on a prior flip.  The compression state
		 * of the scanout GPUVM is a PLANE_CTL attribute (bit 15,
		 * RENDER_DECOMPRESSION_ENABLE) that we only program on first
		 * enable, whereas PAGE_FLIP only rewrites PLANE_SURF.  Flipping
		 * between plain and compressed GPUVMs would leave PLANE_CTL out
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

	get_pipe_dbuf_range(iegd_dev, cfg->pipe, &dbuf_start, &dbuf_end);

	ret = configure_and_enable_plane(iegd_dev, (u8)cfg->pipe, cfg->width, cfg->height, gpu_addr, stride, tiling,
									 dbuf_start, dbuf_end, is_compressed, true);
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

	u8 plane = 0; // Currently, we only support plane 0 for each pipe.

	if (pipe > IEGD_MAX_PIPE) {
		ERR("iegd: Invalid pipe %u\n", (unsigned int)pipe);
		return;
	}

	INFO("iegd: Disabling plane for pipe %u\n", pipe);

	hal_read_reg(PLANE_CTL(pipe, plane), &val);

	if ((val & PLANE_ENABLE) == 0) {
		INFO("iegd: Plane for pipe %u is already disabled\n", pipe);
		return;
	}

	val &= ~PLANE_ENABLE;
	hal_write_reg(PLANE_CTL(pipe, plane), val);

	/* Trigger update */
	hal_write_reg(PLANE_SURF(pipe, plane), 0);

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

/*
 * Weak fallbacks for the EDID API (hal/display/edid.c) and the static monitor
 * config pathway (hal/display/info.c).  Both files are dropped from the build
 * when IEGD_ENABLE_EDID=0; these stubs keep the linker satisfied for any future
 * callers without requiring #if guards at each call site.
 */
void __weak iegd_edid_init(void) {}
int __weak iegd_get_edid(UNUSED struct iegd_device *dev, UNUSED u8 port,
						 UNUSED const struct display_proto_ops *proto_ops, UNUSED struct iegd_edid_info *info)
{
	return -ENODEV;
}
int __weak iegd_get_display_info(UNUSED struct iegd_device *dev, UNUSED struct iegd_edid_info *info) { return -ENODEV; }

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
 * @port_param: DDI port (0=A, 1=B, etc.); values above IEGD_MAX_PORT return -EINVAL
 * @pipe_param: Pipe number (0=A, 1=B, 2=C, 3=D); values above IEGD_MAX_PIPE return -EINVAL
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
int display_hw_init(struct iegd_device *iegd_dev, u32 width, u32 height, u32 port_param, u32 pipe_param,
					enum iegd_display_proto proto, u32 preferred_refresh)
{
	const bool is_dp = iegd_proto_is_dp(proto);
	const struct display_proto_ops *proto_ops = NULL;
	int ret = 0;
	bool transcoder_clock_enabled = false;
	bool ddi_io_after_phy = false;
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

	/* Range-check the full-width values before narrowing, so e.g. port=257
	 * is rejected instead of silently aliasing to port 1.  IEGD_MAX_PORT is a
	 * global cap: the platform decides how many of those ports it has. */
	if (port_param > IEGD_MAX_PORT || port_param >= iegd_dev->platform_desc->num_ddi_ports ||
		pipe_param > IEGD_MAX_PIPE) {
		ERR("iegd: Invalid port/pipe: %u/%u\n", port_param, pipe_param);
		return -EINVAL;
	}
	const u8 port = (u8)port_param;
	const u8 pipe = (u8)pipe_param;

	if (!iegd_proto_supported(proto)) {
		ERR("iegd: Protocol %s is disabled in this build (supported: %s)\n", iegd_proto_name(proto),
			iegd_supported_protocols_desc());
		return -EOPNOTSUPP;
	}

	INFO("iegd: Display config: %ux%u, port=%u, pipe=%u, mode=%s\n", width, height, port, pipe, iegd_proto_name(proto));

	/* PHASE 1: Power Wells */
	INFO("iegd: Starting Phase 1: Power Wells\n");

	ret = power_enable_dbuf(iegd_dev);
	if (ret) {
		ERR("iegd: Failed to enable DBUF power wells: %d\n", ret);
		return ret;
	}

	ret = power_prepare_ddi(iegd_dev, port, pipe);
	if (ret == -EOPNOTSUPP) {
		ret = power_enable_ddi(iegd_dev, port, pipe);
		if (ret) {
			ERR("iegd: Failed to enable DDI-%c power well: %d\n", 'A' + port, ret);
			power_disable_ddi(iegd_dev, port, pipe, !has_initialized_display_except(iegd_dev, port));
			goto cleanup_dbuf;
		}
	} else if (ret) {
		ERR("iegd: Failed to prepare DDI-%c power wells: %d\n", 'A' + port, ret);
		power_disable_ddi(iegd_dev, port, pipe, !has_initialized_display_except(iegd_dev, port));
		goto cleanup_dbuf;
	} else {
		ddi_io_after_phy = true;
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
		if (ddi_buf_is_enabled(iegd_dev, port)) {
			INFO("iegd: DDI-%c was enabled on entry (GOP handover) — disabling before PHY reset\n", 'A' + port);
			disable_ddi_buf(iegd_dev, port);
		}
	}

	/* Power the sideband channel before the EDID probe, while DDI IO is still off */
	if (proto_ops->prepare_aux) {
		ret = proto_ops->prepare_aux(iegd_dev, port);
		if (ret) {
			ERR("iegd: Failed to prepare DDI-%c AUX: %d\n", 'A' + port, ret);
			goto cleanup_ddi;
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
	phy_cfg.device = iegd_dev;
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
	 * PLL ratio and the squash waveform.  configure_cdclk() dispatches to
	 * the platform output ops: on Xe3LPD it selects the lowest operating
	 * point that satisfies min_cdclk = ceil(pxl/2) and skips the write
	 * entirely if the hardware is already correct; platforms that cannot
	 * reprogram CDCLK only validate the BIOS-programmed value.
	 */
	ret = configure_cdclk(iegd_dev, pxl_clk);
	if (ret) {
		ERR("iegd: CDCLK validation failed for %u kHz pixel clock: %d\n", pxl_clk, ret);
		goto cleanup_ddi;
	}

	ret = phy_init(&phy_cfg);
	if (ret) {
		ERR("iegd: Failed to initialize PHY: %d\n", ret);
		goto cleanup_phy;
	}

	if (ddi_io_after_phy) {
		ret = power_enable_ddi(iegd_dev, port, pipe);
		if (ret) {
			ERR("iegd: Failed to enable DDI-%c IO power: %d\n", 'A' + port, ret);
			goto cleanup_phy;
		}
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

	ret = enable_trans_ddi_func(iegd_dev, pipe, port, phy_cfg.lane_count, proto_ops, mode ? mode->hsync_positive : true,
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
	ret = proto_ops->prepare_link ? proto_ops->prepare_link(iegd_dev, port, pipe, phy_cfg.lane_count, phy_cfg.link_rate)
								  : 0;
	if (ret) {
		ERR("iegd: Failed to prepare DP link training: %d\n", ret);
		goto cleanup_pipe;
	}

	ret = enable_ddi_buf(iegd_dev, port, phy_cfg.lane_count, proto_ops);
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

	ret = proto_ops->finish_link ? proto_ops->finish_link(iegd_dev, port, pipe, pxl_clk, &phy_cfg.lane_count) : 0;
	if (ret) {
		goto cleanup_ddi_buf;
	}

	/* PHASE 5: Pipe Enable and Runtime Setup (plane/fb deferred) */
	INFO("iegd: Starting Phase 5: Pipe Enable and Runtime Setup (plane/fb deferred)\n");

	trans_conf_reg = TRANS_OFFSET(pipe) + TRANS_CONF;

	ret = configure_pipe_runtime_controls(iegd_dev, pipe, width, height, pxl_clk, selected_refresh, is_dp);
	if (ret) {
		goto cleanup_ddi_buf;
	}

	ret = configure_pipe_misc(iegd_dev, pipe);
	if (ret) {
		goto cleanup_ddi_buf;
	}

	ret = disable_legacy_vga_output();
	if (ret) {
		goto cleanup_ddi_buf;
	}

	/* GOP writes TRANS_DDI_FUNC_CTL again in the final timing/enable phase */
	ret = enable_trans_ddi_func(iegd_dev, pipe, port, phy_cfg.lane_count, proto_ops, mode ? mode->hsync_positive : true,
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
		if (proto_ops->wait_sink_sync(iegd_dev, port, 3000) != 0) {
			INFO("iegd: DDI-%c SINK_STATUS not set after 3.5 s — attempting cold-boot recovery\n", 'A' + port);

			/*
			 * Tear down the live pipe/transcoder and DDI buffer so the
			 * monitor sees signal-gone, then issue D3→D0 DPCD to reset
			 * its link state machine to warm-standby.  The PHY and PLL
			 * remain powered throughout — only the transport is cycled.
			 */
			disable_pipe_and_transcoder(pipe);
			disable_ddi_buf(iegd_dev, port);
			proto_ops->link_teardown(iegd_dev, port, pipe);
			disable_transcoder_clock(pipe);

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

			ret = enable_trans_ddi_func(iegd_dev, pipe, port, phy_cfg.lane_count, proto_ops,
										mode ? mode->hsync_positive : true, mode ? mode->vsync_positive : true);
			if (ret) {
				IEGD_WARN("iegd: DDI-%c recovery: TRANS_DDI_FUNC_CTL failed\n", 'A' + port);
				goto cleanup_phy;
			}

			hal_write_reg(TRANS_OFFSET(pipe) + DP_TP_CTL,
						  DP_TP_CTL_ENABLE | DP_TP_CTL_TPS1 | DP_TP_CTL_SCRAMBLE_DISABLE);
			ret = enable_ddi_buf(iegd_dev, port, phy_cfg.lane_count, proto_ops);
			if (ret) {
				IEGD_WARN("iegd: DDI-%c recovery: DDI buf enable failed\n", 'A' + port);
				goto cleanup_phy;
			}

			ret =
				proto_ops->finish_link ? proto_ops->finish_link(iegd_dev, port, pipe, pxl_clk, &phy_cfg.lane_count) : 0;
			if (ret) {
				goto cleanup_ddi_buf;
			}

			/* Re-enable pipe */
			ret = enable_trans_ddi_func(iegd_dev, pipe, port, phy_cfg.lane_count, proto_ops,
										mode ? mode->hsync_positive : true, mode ? mode->vsync_positive : true);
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
			if (proto_ops->wait_sink_sync(iegd_dev, port, 3000) == 0) {
				INFO("iegd: DDI-%c sink in sync after cold-boot recovery \xe2\x80\x94 backlight should activate\n",
					 'A' + port);
			} else {
				IEGD_WARN("iegd: DDI-%c SINK_STATUS not set after recovery — backlight may not activate\n", 'A' + port);
			}
		}
	}

	/*
	 * Keep plane disabled until the first PAGE_FLIP(handle) programs a valid
	 * PLANE_SURF address from a userspace-managed scanout GPUVM.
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
	iegd_dev->port_configs[port].connector_type = proto;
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
cleanup_pipe:
	if (transcoder_clock_enabled) {
		disable_pipe_and_transcoder(pipe);
	}
	disable_ddi_buf(iegd_dev, port);
	if (proto_ops->cleanup_port) {
		proto_ops->cleanup_port(iegd_dev, port, pipe);
	}
	if (transcoder_clock_enabled) {
		disable_transcoder_clock(pipe);
	}
cleanup_phy:
	release_aux(proto_ops, iegd_dev, port);
	disable_port_power_and_phy(iegd_dev, port, pipe);
	goto cleanup_dbuf;
cleanup_ddi:
	release_aux(proto_ops, iegd_dev, port);
	power_disable_ddi(iegd_dev, port, pipe, !has_initialized_display_except(iegd_dev, port));
cleanup_dbuf:
	if (!has_initialized_display_except(iegd_dev, port)) {
		power_disable_dbuf(iegd_dev);
	}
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
	unsigned int port = 0;
	bool any_plane_active = false;
	u8 plane = 0; // Currently, we only support plane 0 for each pipe.

	reset_shared_display_state(iegd_dev);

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

		hal_read_reg(PLANE_CTL(pipe, plane), &plane_ctl);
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
	 * Phase B: Disable all transcoders.
	 * disable_pipe_and_transcoder() polls TRANSCONF_STATE_ENABLE, so each
	 * call waits for the hardware to actually stop before proceeding.
	 */
	for (pipe = 0; pipe <= IEGD_MAX_PIPE; pipe++) {
		disable_pipe_and_transcoder(pipe);
	}
	DBG("iegd: GOP teardown: Phase B done (all transcoders disabled)\n");

	/*
	 * Phase C: Disable all DDI buffers, then clocks, every DDI and pipe power
	 * well, and the PHYs (ordered per platform).  This mirrors the teardown order in
	 * display_hw_cleanup_port().
	 * Ports that GOP never touched are safe to call: the helpers check
	 * register state and are idempotent when already disabled.  The GOP
	 * port-to-pipe routing is unknown here, so power is released for all
	 * ports and pipes at once rather than per port/pipe pair.
	 */
	for (port = 0; port < iegd_dev->platform_desc->num_ddi_ports; port++) {
		DBG("iegd: GOP teardown: disabling DDI buffer on port %u\n", port);
		disable_ddi_buf(iegd_dev, (u8)port);
	}
	for (pipe = 0; pipe <= IEGD_MAX_PIPE; pipe++) {
		DBG("iegd: GOP teardown: disabling transcoder clock for pipe %u\n", pipe);
		disable_transcoder_clock(pipe);
	}
	DBG("iegd: GOP teardown: DDI buffers and transcoder clocks off; powering down PHYs and wells\n");
	if (!power_ddi_io_after_phy(iegd_dev)) {
		disable_all_phys(iegd_dev);
	}
	power_disable_all_ddi(iegd_dev);
	if (power_ddi_io_after_phy(iegd_dev)) {
		disable_all_phys(iegd_dev);
	}

	/*
	 * Phase D: Disable DBUF.  display_hw_init() Phase 1 will re-enable it
	 * for the configured outputs; tearing it down here ensures we start from
	 * a known power state rather than inheriting GOP's DBUF slice allocation.
	 */
	DBG("iegd: GOP teardown: disabling DBUF\n");
	power_disable_dbuf(iegd_dev);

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
	struct iegd_buffer_object *scanout_fb = NULL;
	struct iegd_buffer_object *prev_fb = NULL;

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

	disable_plane(pipe);

	/* Disable pipe and transcoder (TRANSCONF=0, TRANS_DDI_FUNC_CTL=0) first,
	 * then disable the DDI buffer and DP transport. The GOP (PtlDisableTranscoder calls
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
	/* Disable DDI buffer */
	disable_ddi_buf(iegd_dev, port);
	if (proto_ops && proto_ops->cleanup_port) {
		proto_ops->cleanup_port(iegd_dev, port, pipe);
	}
	disable_transcoder_clock(pipe);

	/* Shared wells stay on while another display is active */
	disable_port_power_and_phy(iegd_dev, port, pipe);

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
		power_disable_dbuf(iegd_dev);
		reset_shared_display_state(iegd_dev);
	} else {
		INFO("iegd: No active display to cleanup\n");
	}

	INFO("iegd: Display hardware cleanup complete\n");
}

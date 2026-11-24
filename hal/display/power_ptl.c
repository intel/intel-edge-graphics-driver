/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "display/power_platform.h"
#include "regs/cmn_display_regs.h"

/*
 * PTL DBUF slice control registers (S0-S3).
 * Shared by power_enable_dbuf_xe3() and power_disable_dbuf_xe3() so that a future
 * slice addition or removal only needs to be made in one place.
 *
 * PTL DBUF slice addresses:
 *   S0 = 0x45008, S1 = 0x44fe8, S2 = 0x44300, S3 = 0x44304
 */
static const u32 dbuf_slices[] = {DBUF_CTL_S0, DBUF_CTL_S1, DBUF_CTL_S2, DBUF_CTL_S3};

/**
 * power_enable_dbuf_xe3 - Enable all Xe3 Display Buffer (DBUF) power wells
 *
 * Return: 0 on success, -ENODEV if a slice does not latch the power request,
 * -ETIMEDOUT if a slice fails to power up.
 */
static int power_enable_dbuf_xe3(void)
{
	/*
	 * GOP PtlEnableDbufAndMbus() enables all four DBUF slices (S0-S3)
	 * unconditionally.  Our original code only enabled S0 (0x45008), which
	 * worked when loading after GOP (S2/S3 were left enabled by GOP) but
	 * failed after Xe unloads (Xe tears down all slices).  Match GOP and
	 * enable all four slices so display works regardless of prior driver state.
	 */
	u32 val = 0;
	u32 pw_ctl = 0;
	int ret = 0;
	int i = 0;
	bool all_latched = true;

	DBG("Enabling DBUF power wells (all 4 slices)\n");

	/* Request power on all slices first, then poll for state (GOP order) */
	for (i = 0; i < ARRAY_SIZE(dbuf_slices); i++) {
		hal_read_reg(dbuf_slices[i], &val);
		val |= DBUF_POWER_REQUEST;
		hal_write_reg(dbuf_slices[i], val);

		/*
		 * A slice behind an unpowered well ignores the write and reads
		 * back as 0 (seen on a WCL board where GOP never initialised
		 * display and PW_1 was off).
		 */
		hal_read_reg(dbuf_slices[i], &val);
		if (!(val & DBUF_POWER_REQUEST)) {
			all_latched = false;
			hal_read_reg(PWR_WELL_CTL2, &pw_ctl);
			IEGD_WARN("DBUF_S%d (0x%x) did not latch the power request (val=0x%x, PWR_WELL_CTL2=0x%x)\n", i,
					  dbuf_slices[i], val, pw_ctl);
		}
	}

	/*
	 * Every slice is required: the plane buffer allocator partitions the
	 * platform's full dbuf_size_blocks, so running with a slice missing would
	 * hand out blocks that have no backing storage.
	 */
	if (!all_latched) {
		ERR("DBUF slice(s) did not latch the power request; display engine not powered?\n");
		return -ENODEV;
	}

	/* Poll each slice for the STATE bit (in reverse order, matching GOP) */
	for (i = ARRAY_SIZE(dbuf_slices) - 1; i >= 0; i--) {
		ret = display_power_wait_for_state(dbuf_slices[i], DBUF_POWER_STATE, POWER_WELL_TIMEOUT_US);
		if (ret) {
			ERR("Failed to enable DBUF_S%d (0x%x)\n", i, dbuf_slices[i]);
			return ret;
		}
	}

	DBG("DBUF all slices enabled\n");
	return 0;
}

/**
 * power_disable_dbuf_xe3 - Disable all Xe3 Display Buffer (DBUF) power wells
 */
static void power_disable_dbuf_xe3(void)
{
	u32 val = 0;
	int i = 0;

	DBG("Disabling DBUF power wells (all 4 slices)\n");

	for (i = 0; i < ARRAY_SIZE(dbuf_slices); i++) {
		hal_read_reg(dbuf_slices[i], &val);
		val &= ~DBUF_POWER_REQUEST;
		hal_write_reg(dbuf_slices[i], val);
	}

	DBG("DBUF all slices disabled\n");
}

/**
 * power_enable_ddi_xe3 - Enable DDI and pipe power wells
 * @port: DDI port number (used for validation and logging)
 * @pipe: Display pipe driving @port; selects the pipe power well
 *
 * On Xe3LPD/PTL, PW_A serves a dual role: it powers both the DDI-A PHY
 * *and* the entire pipe-A hardware block (0x70xxx: planes, watermarks,
 * MBUS D-Box, ARB, CHICKEN).  Any display session using pipe 0 — whether
 * on DDI-A (DP) or DDI-B/C/D (HDMI) — therefore requires PW_A to be on
 * for the plane and watermark registers to be accessible.
 *
 * PW_A is a child of PW_1 which is kept alive by DMC.
 *
 * PW_B must also be requested for all sessions, including DDI-A (DP) on
 * pipe 0.  Without PW_B, display output register 0x45424 bit 6 is not set
 * by hardware, which breaks the display output path even for pipe A.  This
 * was observed on PTL: after an HDMI session released PW_B, any subsequent
 * DP session would train the link but produce no video.  Requesting PW_B
 * (plus its parent PW_2) for all ports restores the full display fabric.
 *
 * Return: 0 on success, -EINVAL for invalid input, or -ETIMEDOUT on timeout.
 */
static int power_enable_ddi_xe3(u8 port, u8 pipe)
{
	u32 val = 0;
	u32 pipe_pw_idx = 0;
	u32 req_mask = 0;
	u32 state_mask = 0;

	if (port > IEGD_MAX_PORT) {
		ERR("Invalid DDI port %u (must be 0-%u)\n", (unsigned int)port, IEGD_MAX_PORT);
		return -EINVAL;
	}

	/* Pipe power wells are independent of the connector port. */
	switch (pipe) {
	case 0: /* Pipe A */
		pipe_pw_idx = PWR_WELL_IDX_PW_A;
		break;
	case 1: /* Pipe B */
		pipe_pw_idx = PWR_WELL_IDX_PW_B;
		break;
	case 2: /* Pipe C */
		pipe_pw_idx = PWR_WELL_IDX_PW_C;
		break;
	case 3: /* Pipe D */
		pipe_pw_idx = PWR_WELL_IDX_PW_D;
		break;
	default:
		ERR("Invalid pipe %u (must be 0-%u)\n", (unsigned int)pipe, IEGD_MAX_PIPE);
		return -EINVAL;
	}

	/*
	 * All sessions need PW_2 (parent of PW_B/C/D), PW_B (required for
	 * display output on all ports — without it reg 0x45424 bit 6 is not
	 * set and no video reaches the monitor), and PW_A (gates pipe-A
	 * hardware: planes, watermarks, MBUS).  On top of that base, request
	 * the selected pipe well (pipe_pw_idx).  For pipes A and B, pipe_pw_idx
	 * overlaps the shared base — OR'ing them in is harmless.
	 */
	req_mask = PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_2) | PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_B) |
			   PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_A) | PWR_WELL_CTL_REQ(pipe_pw_idx);
	state_mask = PWR_WELL_CTL_STATE(PWR_WELL_IDX_PW_2) | PWR_WELL_CTL_STATE(PWR_WELL_IDX_PW_B) |
				 PWR_WELL_CTL_STATE(PWR_WELL_IDX_PW_A) | PWR_WELL_CTL_STATE(pipe_pw_idx);

	INFO("Enabling DDI-%c / pipe %c power well(s)\n", 'A' + port, 'A' + pipe);

	/* Read current power well state */
	hal_read_reg(PWR_WELL_CTL2, &val);

	INFO("DDI-%c: PWR_WELL_CTL2 (0x%x)=0x%x, req_mask=0x%x, state_mask=0x%x\n", 'A' + port, PWR_WELL_CTL2, val,
		 req_mask, state_mask);

	/* Request parent PW2 and selected pipe well */
	val |= req_mask;
	hal_write_reg(PWR_WELL_CTL2, val);

	if (display_power_wait_for_state(PWR_WELL_CTL2, state_mask, POWER_WELL_TIMEOUT_US)) {
		ERR("Failed to enable DDI-%c power well(s): req_mask=0x%x state_mask=0x%x\n", 'A' + port, req_mask, state_mask);
		return -ETIMEDOUT;
	}

	hal_read_reg(PWR_WELL_CTL2, &val);

	INFO("DDI-%c / pipe %c power well enabled (PWR_WELL_CTL2=0x%x)\n", 'A' + port, 'A' + pipe, val);
	return 0;
}

/**
 * power_disable_ddi_xe3 - Disable power wells for a display pipe
 * @port: DDI port number (unused; wells are selected by pipe)
 * @pipe: Display pipe number
 * @release_shared_wells: Release the common fabric wells when no display
 *                        remains active
 *
 * PW_A, PW_B, and PW_2 are shared by all display sessions and must remain
 * requested while another display is active.  PW_C and PW_D are exclusive
 * to their corresponding pipes and can be released independently.
 */
static void power_disable_ddi_xe3(u8 port, u8 pipe, bool release_shared_wells)
{
	u32 val = 0;
	u32 pipe_pw_idx = 0;
	u32 req_mask = 0;
	u32 shared_mask =
		PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_A) | PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_B) | PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_2);

	/* Select the well by pipe; connector routing is independent. */
	switch (pipe) {
	case 0: /* Pipe A */
		pipe_pw_idx = PWR_WELL_IDX_PW_A;
		break;
	case 1: /* Pipe B */
		pipe_pw_idx = PWR_WELL_IDX_PW_B;
		break;
	case 2: /* Pipe C */
		pipe_pw_idx = PWR_WELL_IDX_PW_C;
		break;
	case 3: /* Pipe D */
		pipe_pw_idx = PWR_WELL_IDX_PW_D;
		break;
	default:
		ERR("Invalid pipe %u (must be 0-%u)\n", (unsigned int)pipe, IEGD_MAX_PIPE);
		return;
	}

	/* PW_A and PW_B are shared requirements, not independently owned by
	 * pipes A and B.  Only drop them with the final display session.
	 */
	if (release_shared_wells) {
		req_mask |= shared_mask;
	}
	if (pipe > 1) {
		req_mask |= PWR_WELL_CTL_REQ(pipe_pw_idx);
	}

	INFO("Disabling pipe %c power well(s), shared=%u\n", 'A' + pipe, release_shared_wells);

	hal_read_reg(PWR_WELL_CTL2, &val);

	val &= ~req_mask;
	hal_write_reg(PWR_WELL_CTL2, val);

	INFO("Pipe %c power well(s) disabled\n", 'A' + pipe);
}

/**
 * power_disable_all_ddi_xe3 - Release all Xe3 pipe and shared display power wells
 *
 * Clears the driver's PW_A-PW_D and PW_2 requests, the same end state as
 * releasing every pipe followed by the final shared-well release.
 */
static void power_disable_all_ddi_xe3(void)
{
	u32 req_mask = PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_A) | PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_B) |
				   PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_C) | PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_D) |
				   PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_2);

	INFO("Disabling all pipe power wells\n");
	hal_rmw_reg(PWR_WELL_CTL2, req_mask, 0);
}

/**
 * power_init_xe3 - Request PW_1 so the display engine registers are accessible
 * @iegd_dev: IEGD device structure (unused)
 *
 * PW_1 is normally left on by GOP/DMC.  On boards where firmware never
 * initialised display, PWR_WELL_CTL2 reads 0 and DBUF_CTL_S* ignore writes
 * until PW_1 is requested, so request it explicitly before touching DBUF.
 * Requesting an already-powered well is harmless.
 *
 * Return: 0 on success, -ETIMEDOUT if PW_1 does not power up.
 */
static int power_init_xe3(struct iegd_device *iegd_dev)
{
	u32 val = 0;

	(void)iegd_dev;

	hal_rmw_reg(PWR_WELL_CTL2, 0, PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_1));
	if (display_power_wait_for_state(PWR_WELL_CTL2, PWR_WELL_CTL_STATE(PWR_WELL_IDX_PW_1), POWER_WELL_TIMEOUT_US)) {
		hal_read_reg(PWR_WELL_CTL2, &val);
		ERR("PW_1 did not power up (PWR_WELL_CTL2=0x%x)\n", val);
		return -ETIMEDOUT;
	}

	/* Registers in the well are only reliable once PG1 distribution completes. */
	if (display_power_wait_for_state(PTL_FUSE_STATUS, PTL_FUSE_PG1_DIST_STATUS, POWER_WELL_TIMEOUT_US)) {
		IEGD_WARN("PG1 fuse distribution did not complete after PW_1 enable\n");
	}

	hal_read_reg(PWR_WELL_CTL2, &val);
	INFO("PW_1 enabled (PWR_WELL_CTL2=0x%x)\n", val);
	return 0;
}

/**
 * power_fini_xe3 - Release the driver's PW_1 request
 */
static void power_fini_xe3(void) { hal_rmw_reg(PWR_WELL_CTL2, PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_1), 0); }

const struct iegd_display_power_ops iegd_display_power_ptl_ops = {
	.init = power_init_xe3,
	.fini = power_fini_xe3,
	.enable_dbuf = power_enable_dbuf_xe3,
	.disable_dbuf = power_disable_dbuf_xe3,
	.enable_ddi = power_enable_ddi_xe3,
	.disable_ddi = power_disable_ddi_xe3,
	.disable_all_ddi = power_disable_all_ddi_xe3,
	.pipe_powered = NULL,
};

// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * Display Power Well Management
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "display/init.h"
#include "regs/xe_display_regs.h"

/**
 * wait_for_power_state - Poll for power well state bit
 * @reg: Register address to poll
 * @mask: Bit mask to check
 * @timeout_us: Timeout in microseconds
 *
 * Return: 0 if state bit set within timeout, -ETIMEDOUT otherwise
 */
static int wait_for_power_state(u32 reg, u32 mask, u32 timeout_us)
{
	u32 val = 0;
	int i = 0;

	/* Poll every 10us, up to timeout */
	for (i = 0; i < timeout_us / 10; i++) {
		hal_read_reg(reg, &val);
		if ((val & mask) == mask) {
			return 0;
		}
		oal_udelay(10);
	}

	ERR("Timeout waiting for power state on reg 0x%x, mask 0x%x (val=0x%x)\n", reg, mask, val);
	return -ETIMEDOUT;
}

/*
 * PTL DBUF slice control registers (S0-S3).
 * Shared by power_enable_dbuf() and power_disable_dbuf() so that a future
 * slice addition or removal only needs to be made in one place.
 *
 * PTL DBUF slice addresses:
 *   S0 = 0x45008, S1 = 0x44fe8, S2 = 0x44300, S3 = 0x44304
 */
static const u32 dbuf_slices[] = {DBUF_CTL_S0, DBUF_CTL_S1, DBUF_CTL_S2, DBUF_CTL_S3};

/**
 * power_enable_dbuf - Enable Display Buffer (DBUF) power wells
 */
int power_enable_dbuf(void)
{
	/*
	 * GOP PtlEnableDbufAndMbus() enables all four DBUF slices (S0-S3)
	 * unconditionally.  Our original code only enabled S0 (0x45008), which
	 * worked when loading after GOP (S2/S3 were left enabled by GOP) but
	 * failed after Xe unloads (Xe tears down all slices).  Match GOP and
	 * enable all four slices so display works regardless of prior driver state.
	 */
	u32 val = 0;
	int ret = 0;
	int i = 0;

	DBG("Enabling DBUF power wells (all 4 slices)\n");

	/* Request power on all slices first, then poll for state (GOP order) */
	for (i = 0; i < ARRAY_SIZE(dbuf_slices); i++) {
		hal_read_reg(dbuf_slices[i], &val);
		val |= DBUF_POWER_REQUEST;
		hal_write_reg(dbuf_slices[i], val);
	}

	/* Poll each slice for the STATE bit (in reverse order, matching GOP) */
	for (i = ARRAY_SIZE(dbuf_slices) - 1; i >= 0; i--) {
		ret = wait_for_power_state(dbuf_slices[i], DBUF_POWER_STATE, POWER_WELL_TIMEOUT_US);
		if (ret) {
			ERR("Failed to enable DBUF_S%d (0x%x)\n", i, dbuf_slices[i]);
			return ret;
		}
	}

	DBG("DBUF all slices enabled\n");
	return 0;
}

/**
 * power_disable_dbuf - Disable Display Buffer (DBUF) power wells
 */
void power_disable_dbuf(void)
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
 * power_enable_ddi - Enable DDI power wells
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
 */
int power_enable_ddi(u8 port)
{
	u32 val = 0;
	u32 pipe_pw_idx = 0;
	u32 req_mask = 0;
	u32 state_mask = 0;

	if (port > IEGD_MAX_PORT) {
		ERR("Invalid DDI port %u (must be 0-%u)\n", (unsigned int)port, IEGD_MAX_PORT);
	}

	/* Determine pipe power well index for this port */
	switch (port) {
	case 0: /* DDI-A — PW_A */
		pipe_pw_idx = PWR_WELL_IDX_PW_A;
		break;
	case 1: /* DDI-B — PW_B, child of PW_2 */
		pipe_pw_idx = PWR_WELL_IDX_PW_B;
		break;
	case 2: /* DDI-C — PW_C, child of PW_2 */
		pipe_pw_idx = PWR_WELL_IDX_PW_C;
		break;
	case 3: /* DDI-D — PW_D, child of PW_2 */
		pipe_pw_idx = PWR_WELL_IDX_PW_D;
		break;
	default:
		return -EINVAL;
	}

	/*
	 * All sessions need PW_2 (parent of PW_B/C/D), PW_B (required for
	 * display output on all ports — without it reg 0x45424 bit 6 is not
	 * set and no video reaches the monitor), and PW_A (gates pipe-A
	 * hardware: planes, watermarks, MBUS).  On top of that base, request
	 * the per-DDI well (pipe_pw_idx).  For ports 0 and 1, pipe_pw_idx is
	 * PW_A and PW_B respectively — OR'ing them into the base is harmless.
	 */
	req_mask = PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_2) | PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_B) |
			   PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_A) | PWR_WELL_CTL_REQ(pipe_pw_idx);
	state_mask = PWR_WELL_CTL_STATE(PWR_WELL_IDX_PW_2) | PWR_WELL_CTL_STATE(PWR_WELL_IDX_PW_B) |
				 PWR_WELL_CTL_STATE(PWR_WELL_IDX_PW_A) | PWR_WELL_CTL_STATE(pipe_pw_idx);

	INFO("Enabling DDI-%c power well(s)\n", 'A' + port);

	/* Read current power well state */
	hal_read_reg(PWR_WELL_CTL2, &val);

	INFO("DDI-%c: PWR_WELL_CTL2 (0x%x)=0x%x, req_mask=0x%x, state_mask=0x%x\n", 'A' + port, PWR_WELL_CTL2, val,
		 req_mask, state_mask);

	/* Request parent PW2 and selected DDI well */
	val |= req_mask;
	hal_write_reg(PWR_WELL_CTL2, val);

	if (wait_for_power_state(PWR_WELL_CTL2, state_mask, POWER_WELL_TIMEOUT_US)) {
		ERR("Failed to enable DDI-%c power well(s): req_mask=0x%x state_mask=0x%x\n", 'A' + port, req_mask, state_mask);
		return -ETIMEDOUT;
	}

	hal_read_reg(PWR_WELL_CTL2, &val);

	INFO("DDI-%c power well enabled (PWR_WELL_CTL2=0x%x)\n", 'A' + port, val);
	return 0;
}

/**
 * power_disable_ddi - Disable DDI power wells
 *
 * Mirror of power_enable_ddi(): port 0 clears PW_A + PW_2 + PW_B;
 * ports 1-3 clear the per-port well (PW_B/C/D) and PW_2 + PW_B.
 * PW_A is only released for port 0 (it gates the pipe-A hardware block
 * and must stay on while any other DDI session is active).
 */
void power_disable_ddi(u8 port)
{
	u32 val = 0;
	u32 pipe_pw_idx = 0;
	u32 req_mask = 0;

	if (port > IEGD_MAX_PORT) {
		ERR("Invalid DDI port %u (must be 0-%u)\n", (unsigned int)port, IEGD_MAX_PORT);
	}

	/* Determine pipe power well index for this port */
	switch (port) {
	case 0: /* DDI-A — PW_A + PW_2 + PW_B (all needed for display output) */
		pipe_pw_idx = PWR_WELL_IDX_PW_A;
		break;
	case 1: /* DDI-B — PW_B, child of PW_2 */
		pipe_pw_idx = PWR_WELL_IDX_PW_B;
		break;
	case 2: /* DDI-C — PW_C, child of PW_2 */
		pipe_pw_idx = PWR_WELL_IDX_PW_C;
		break;
	case 3: /* DDI-D — PW_D, child of PW_2 */
		pipe_pw_idx = PWR_WELL_IDX_PW_D;
		break;
	default:
		return;
	}

	/*
	 * Release PW_2, PW_B, and the per-DDI well (pipe_pw_idx).
	 * For port 0, pipe_pw_idx = PW_A so PW_A is included implicitly.
	 * For ports 1-3, PW_A is intentionally left enabled (it gates the
	 * pipe-A hardware block regardless of which DDI is in use).
	 */
	req_mask =
		PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_2) | PWR_WELL_CTL_REQ(PWR_WELL_IDX_PW_B) | PWR_WELL_CTL_REQ(pipe_pw_idx);

	INFO("Disabling DDI-%c power well(s)\n", 'A' + port);

	hal_read_reg(PWR_WELL_CTL2, &val);

	val &= ~req_mask;
	hal_write_reg(PWR_WELL_CTL2, val);

	INFO("DDI-%c power well(s) disabled\n", 'A' + port);
}

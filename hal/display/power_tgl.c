/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "display/power_platform.h"
#include "display/phy.h"
#include "display/tgl_phy.h"
#include "regs/cmn_display_regs.h"

struct power_well_tgl
{
	u32 request;
	u32 state;
	u32 fuse;
};

/*
 * PW1-PW5 in enable order.  The wells are nested: each one requires every
 * lower well.  Pipe A lives in PW1 and pipes B-D in PW3-PW5.
 */
static const struct power_well_tgl power_wells_tgl[] = {
	{GEN12_PW1_REQUEST, GEN12_PW1_STATE, GEN12_FUSE_PG_DIST_STATUS(1)},
	{GEN12_PW2_REQUEST, GEN12_PW2_STATE, GEN12_FUSE_PG_DIST_STATUS(2)},
	{GEN12_PW3_REQUEST, GEN12_PW3_STATE, GEN12_FUSE_PG_DIST_STATUS(3)},
	{GEN12_PW4_REQUEST, GEN12_PW4_STATE, GEN12_FUSE_PG_DIST_STATUS(4)},
	{GEN12_PW5_REQUEST, GEN12_PW5_STATE, GEN12_FUSE_PG_DIST_STATUS(5)},
};

#define POWER_WELL_TGL_PW1 0
#define POWER_WELL_TGL_PW2 1
#define POWER_WELL_TGL_PW3 2
#define POWER_WELL_TGL_NUM_PIPES 4

/* Indexed by IEGD DDI port: A, B, C, then (with Dekel PHY support) DDI 3 and 4. */
static const u32 ddi_io_request_tgl[] = {
	GEN12_DDI_IO_A_REQUEST,	  GEN12_DDI_IO_B_REQUEST,	GEN12_DDI_IO_C_REQUEST,
#if IEGD_ENABLE_TGL_DKL
	GEN12_DDI_IO_TC1_REQUEST, GEN12_DDI_IO_TC2_REQUEST,
#endif
};

static const u32 ddi_io_state_tgl[] = {
	GEN12_DDI_IO_A_STATE,	GEN12_DDI_IO_B_STATE,	GEN12_DDI_IO_C_STATE,
#if IEGD_ENABLE_TGL_DKL
	GEN12_DDI_IO_TC1_STATE, GEN12_DDI_IO_TC2_STATE,
#endif
};

/* Every DDI IO request bit the driver can set, for release at teardown. */
static u32 ddi_io_request_all_tgl(void)
{
	u32 mask = 0;
	unsigned int idx = 0;

	for (idx = 0; idx < ARRAY_SIZE(ddi_io_request_tgl); idx++) {
		mask |= ddi_io_request_tgl[idx];
	}
	return mask;
}

/*
 * Pipes whose power wells the driver currently holds.  Needed because the
 * nested pipe wells are shared: PW3 for pipe B is also a parent of pipe C and
 * pipe D.  Display power operations are serialized by the display init and
 * cleanup paths, which already program these global registers.
 */
static u8 powered_pipes_tgl;

#if IEGD_ENABLE_TGL_DKL
/*
 * Dekel PHY ports whose wells the driver holds.  Their AUX and DDI IO power
 * domains sit in PW3 whichever pipe drives them, so PW3 must stay on for them.
 */
static u8 powered_tc_ports_tgl;
#endif

/**
 * power_pipe_well_tgl - Return the index of the power well containing a pipe
 * @pipe: Display pipe number (0=A .. 3=D)
 *
 * Return: Index into power_wells_tgl[].
 */
static unsigned int power_pipe_well_tgl(u8 pipe) { return pipe ? (unsigned int)pipe + 1u : POWER_WELL_TGL_PW1; }

/**
 * power_well_enable_tgl - Request a TGL power well and wait until it is usable
 * @idx: Index into power_wells_tgl[]
 *
 * Waits for the well state and then for the matching power-gate fuse
 * distribution, as required before accessing registers in the well.
 *
 * Return: 0 on success or -ETIMEDOUT.
 */
static int power_well_enable_tgl(unsigned int idx)
{
	const struct power_well_tgl *well = &power_wells_tgl[idx];

	hal_rmw_reg(PWR_WELL_CTL2, 0, well->request);
	if (display_power_wait_for_state(PWR_WELL_CTL2, well->state, POWER_WELL_TIMEOUT_US)) {
		ERR("iegd: TGL PW%u enable timed out\n", idx + 1);
		return -ETIMEDOUT;
	}
	if (display_power_wait_for_state(GEN12_FUSE_STATUS, well->fuse, POWER_WELL_TIMEOUT_US)) {
		ERR("iegd: TGL PG%u fuse distribution timed out\n", idx + 1);
		return -ETIMEDOUT;
	}

	return 0;
}

/**
 * power_release_pipe_wells_tgl - Release pipe wells no longer needed
 * @release_pw2: Also release PW2 once no pipe well remains requested
 *
 * Keeps every well needed by the pipes in powered_pipes_tgl and releases the
 * rest from PW5 down, the reverse of the enable order.  PW1 is left to
 * power_fini_tgl().
 */
static void power_release_pipe_wells_tgl(bool release_pw2)
{
	unsigned int keep = POWER_WELL_TGL_PW2;
	unsigned int idx = 0;
	u8 pipe = 0;

	for (pipe = 1; pipe < POWER_WELL_TGL_NUM_PIPES; pipe++) {
		if (powered_pipes_tgl & BIT(pipe)) {
			keep = power_pipe_well_tgl(pipe);
		}
	}
#if IEGD_ENABLE_TGL_DKL
	if (powered_tc_ports_tgl && keep < POWER_WELL_TGL_PW3) {
		keep = POWER_WELL_TGL_PW3;
	}
#endif

	for (idx = ARRAY_SIZE(power_wells_tgl) - 1; idx > keep; idx--) {
		hal_rmw_reg(PWR_WELL_CTL2, power_wells_tgl[idx].request, 0);
	}
	if (release_pw2 && keep == POWER_WELL_TGL_PW2) {
		hal_rmw_reg(PWR_WELL_CTL2, power_wells_tgl[POWER_WELL_TGL_PW2].request, 0);
	}
}

/**
 * power_disable_ddi_io_tgl - Release a TGL port's DDI IO power request
 * @port: DDI port number (0=A, 1=B, 2=C, 3 and 4 with Dekel PHY support)
 *
 * Waits for the IO state to clear and warns on timeout.
 */
static void power_disable_ddi_io_tgl(u8 port)
{
	hal_rmw_reg(GEN12_PWR_WELL_CTL_DDI2, ddi_io_request_tgl[port], 0);
	if (display_power_wait_for_clear(GEN12_PWR_WELL_CTL_DDI2, ddi_io_state_tgl[port], POWER_WELL_TIMEOUT_US)) {
		IEGD_WARN("iegd: DDI-%c power state did not clear\n", 'A' + port);
	}
}

/**
 * power_init_tgl - Initialize TGL display power while preserving BIOS CDCLK
 *
 * Disables display DC states and DPMG clock gating, enables the PCH reset
 * handshake, programs the PCH RAWCLK, runs Combo PHY compensation, verifies
 * PG0 distribution, requests power well 1 and waits for its PG1 fuse
 * distribution, then requests DBUF slice 0. The BIOS CDCLK configuration is
 * left unchanged.
 *
 * Return: 0 on success, -EIO if PG0 is unavailable, a PHY pre-init error, or
 * -ETIMEDOUT on timeout.
 */
static int power_init_tgl(struct iegd_device *iegd_dev)
{
	u32 val = 0;
	u32 sfuse = 0;
	int ret = 0;

	hal_read_reg(GEN12_DC_STATE_EN, &val);
	if (val) {
		hal_write_reg(GEN12_DC_STATE_EN, GEN12_DC_STATE_DISABLE);
	}

	hal_rmw_reg(GEN12_SOUTH_DSPCLK_GATE_D, 0, GEN12_PCH_DPMGUNIT_CLOCK_GATE_DISABLE);

	hal_read_reg(GEN12_NDE_RSTWRN_OPT, &val);
	val |= GEN12_RST_PCH_HANDSHAKE_EN;
	hal_write_reg(GEN12_NDE_RSTWRN_OPT, val);

	hal_read_reg(GEN12_SFUSE_STRAP, &sfuse);
	/* DIV and DEN encode their value minus one: 24 MHz, or 19 + 1/5 = 19.2 MHz. */
	if (sfuse & GEN12_SFUSE_STRAP_RAW_FREQUENCY) {
		val = GEN12_CNP_RAWCLK_DIV(24 - 1);
	} else {
		val = GEN12_CNP_RAWCLK_DIV(19 - 1) | GEN12_CNP_RAWCLK_DEN(5 - 1) | GEN12_ICP_RAWCLK_NUM(1);
	}
	hal_write_reg(GEN12_PCH_RAWCLK_FREQ, val);

	ret = phy_pre_init(iegd_dev);
	if (ret) {
		ERR("iegd: TGL Combo PHY pre-initialization failed: %d\n", ret);
		return ret;
	}

	hal_read_reg(GEN12_FUSE_STATUS, &val);
	if (!(val & GEN12_FUSE_PG0_DIST_STATUS)) {
		ERR("iegd: TGL PG0 is not distributed (FUSE_STATUS=0x%08x)\n", val);
		return -EIO;
	}

	ret = power_well_enable_tgl(POWER_WELL_TGL_PW1);
	if (ret) {
		return ret;
	}

	hal_read_reg(CDCLK_CTL, &val);
	INFO("iegd: TGL CDCLK_CTL=0x%08x (BIOS state preserved)\n", val);

	hal_read_reg(DBUF_CTL_S0, &val);
	val |= DBUF_POWER_REQUEST;
	hal_write_reg(DBUF_CTL_S0, val);
	ret = display_power_wait_for_state(DBUF_CTL_S0, DBUF_POWER_STATE, POWER_WELL_TIMEOUT_US);
	if (ret) {
		ERR("iegd: TGL DBUF S0 enable timed out\n");
		return ret;
	}

	INFO("iegd: TGL display power initialization complete\n");
	return 0;
}

/**
 * power_fini_tgl - Release all driver-owned TGL display power requests
 *
 * Releases the DDI IO wells, PW5-PW2, DBUF slice 0, and finally PW1, and
 * forgets every tracked pipe.
 */
static void power_fini_tgl(void)
{
	u32 val = 0;

	hal_rmw_reg(GEN12_PWR_WELL_CTL_DDI2, ddi_io_request_all_tgl(), 0);

	powered_pipes_tgl = 0;
#if IEGD_ENABLE_TGL_DKL
	powered_tc_ports_tgl = 0;
#endif
	power_release_pipe_wells_tgl(true);

	hal_read_reg(DBUF_CTL_S0, &val);
	val &= ~DBUF_POWER_REQUEST;
	hal_write_reg(DBUF_CTL_S0, val);

	hal_rmw_reg(PWR_WELL_CTL2, GEN12_PW1_REQUEST, 0);
}

/**
 * power_enable_dbuf_tgl - Request power for TGL DBUF slice 0
 *
 * Return: 0 when powered, -ETIMEDOUT if the state does not assert.
 */
static int power_enable_dbuf_tgl(void)
{
	u32 val = 0;

	hal_read_reg(DBUF_CTL_S0, &val);
	val |= DBUF_POWER_REQUEST;
	hal_write_reg(DBUF_CTL_S0, val);

	return display_power_wait_for_state(DBUF_CTL_S0, DBUF_POWER_STATE, POWER_WELL_TIMEOUT_US);
}

/**
 * power_disable_dbuf_tgl - Clear the power request for active TGL DBUF slice 0
 */
static void power_disable_dbuf_tgl(void)
{
	u32 val = 0;

	hal_read_reg(DBUF_CTL_S0, &val);
	if (!(val & DBUF_POWER_STATE)) {
		INFO("iegd: TGL DBUF S0 disable requested, but already off\n");
	} else {
		val &= ~DBUF_POWER_REQUEST;
		hal_write_reg(DBUF_CTL_S0, val);
		INFO("iegd: TGL DBUF S0 disable requested\n");
	}
}

/**
 * power_prepare_ddi_tgl - Enable the TGL power wells needed before PHY setup
 * @port: DDI port number (0=A, 1=B, 2=C, 3 and 4 with Dekel PHY support)
 * @pipe: Display pipe driving @port (0=A .. 3=D)
 *
 * Requests PW1 and PW2, disables display DC states, then requests the nested
 * wells up to the one containing @pipe (PW3 for pipe B, PW4 for pipe C, PW5
 * for pipe D). The port's IO power is requested later by power_enable_ddi_tgl().
 *
 * Return: 0 on success, -EINVAL for an invalid port or pipe, or -ETIMEDOUT on timeout.
 */
static int power_prepare_ddi_tgl(u8 port, u8 pipe)
{
	unsigned int idx = 0;
	unsigned int last = 0;
	u32 val = 0;
	int ret = 0;

	if (port >= ARRAY_SIZE(ddi_io_request_tgl)) {
		ERR("iegd: Invalid TGL DDI port %u\n", port);
		return -EINVAL;
	}
	if (pipe >= POWER_WELL_TGL_NUM_PIPES) {
		ERR("iegd: Invalid TGL pipe %u\n", pipe);
		return -EINVAL;
	}
	last = power_pipe_well_tgl(pipe);

	powered_pipes_tgl |= (u8)BIT(pipe);

	for (idx = POWER_WELL_TGL_PW1; idx <= POWER_WELL_TGL_PW2; idx++) {
		ret = power_well_enable_tgl(idx);
		if (ret) {
			return ret;
		}
	}

	hal_read_reg(GEN12_DC_STATE_EN, &val);
	if (val) {
		hal_write_reg(GEN12_DC_STATE_EN, GEN12_DC_STATE_DISABLE);
		hal_read_reg(GEN12_DC_STATE_EN, &val);
	}

#if IEGD_ENABLE_TGL_DKL
	if (tgl_port_is_tc(port)) {
		powered_tc_ports_tgl |= (u8)BIT(port);
		if (last < POWER_WELL_TGL_PW3) {
			last = POWER_WELL_TGL_PW3;
		}
	}
#endif

	for (idx = POWER_WELL_TGL_PW2 + 1; idx <= last; idx++) {
		ret = power_well_enable_tgl(idx);
		if (ret) {
			return ret;
		}
	}

	return 0;
}

/**
 * power_enable_ddi_tgl - Enable the TGL DDI IO power for a port
 * @port: DDI port number (0=A, 1=B, 2=C, 3 and 4 with Dekel PHY support)
 * @pipe: Display pipe driving @port; its wells were enabled by power_prepare_ddi_tgl()
 *
 * Return: 0 on success, -EINVAL for an invalid port or pipe, or -ETIMEDOUT on timeout.
 */
static int power_enable_ddi_tgl(u8 port, u8 pipe)
{
	if (port >= ARRAY_SIZE(ddi_io_request_tgl)) {
		ERR("iegd: Invalid TGL DDI port %u\n", port);
		return -EINVAL;
	}
	if (pipe >= POWER_WELL_TGL_NUM_PIPES) {
		ERR("iegd: Invalid TGL pipe %u\n", pipe);
		return -EINVAL;
	}

	hal_rmw_reg(GEN12_PWR_WELL_CTL_DDI2, 0, ddi_io_request_tgl[port]);
	return display_power_wait_for_state(GEN12_PWR_WELL_CTL_DDI2, ddi_io_state_tgl[port], POWER_WELL_TIMEOUT_US);
}

/**
 * power_disable_ddi_tgl - Release a TGL port's DDI IO and pipe power requests
 * @port: DDI port number (0=A, 1=B, 2=C, 3 and 4 with Dekel PHY support)
 * @pipe: Display pipe that was driving @port (0=A .. 3=D)
 * @release_shared_wells: No other display remains; forget every tracked pipe
 *                        and also release PW2
 *
 * Pipe wells still needed by another powered pipe stay requested. PW1 is
 * released by power_fini_tgl().
 */
static void power_disable_ddi_tgl(u8 port, u8 pipe, bool release_shared_wells)
{
	if (port < ARRAY_SIZE(ddi_io_request_tgl)) {
		power_disable_ddi_io_tgl(port);
	}

	if (pipe < POWER_WELL_TGL_NUM_PIPES) {
		powered_pipes_tgl &= (u8)~BIT(pipe);
	}
#if IEGD_ENABLE_TGL_DKL
	powered_tc_ports_tgl &= (u8)~BIT(port);
#endif
	if (release_shared_wells) {
		powered_pipes_tgl = 0;
#if IEGD_ENABLE_TGL_DKL
		powered_tc_ports_tgl = 0;
#endif
	}
	power_release_pipe_wells_tgl(release_shared_wells);
}

/**
 * power_disable_all_ddi_tgl - Release every TGL DDI IO and pipe power request
 *
 * Releases the IO wells of all combo ports, PW5-PW3 and PW2.  PW1 and DBUF
 * are left for display power initialization and DBUF handling.
 */
static void power_disable_all_ddi_tgl(void)
{
	unsigned int port = 0;

	for (port = 0; port < ARRAY_SIZE(ddi_io_request_tgl); port++) {
		power_disable_ddi_io_tgl(port);
	}

	powered_pipes_tgl = 0;
#if IEGD_ENABLE_TGL_DKL
	powered_tc_ports_tgl = 0;
#endif
	power_release_pipe_wells_tgl(true);
}

/**
 * power_pipe_powered_tgl - Check whether the power well containing a pipe is on
 * @pipe: Display pipe number (0=A .. 3=D)
 *
 * Return: true if the pipe's registers are powered, false otherwise.
 */
static bool power_pipe_powered_tgl(u8 pipe)
{
	u32 val = 0;

	if (pipe >= POWER_WELL_TGL_NUM_PIPES) {
		return false;
	}

	hal_read_reg(PWR_WELL_CTL2, &val);
	return val & power_wells_tgl[power_pipe_well_tgl(pipe)].state;
}

const struct iegd_display_power_ops iegd_display_power_tgl_ops = {
	.init = power_init_tgl,
	.fini = power_fini_tgl,
	.enable_dbuf = power_enable_dbuf_tgl,
	.disable_dbuf = power_disable_dbuf_tgl,
	.prepare_ddi = power_prepare_ddi_tgl,
	.enable_ddi = power_enable_ddi_tgl,
	.disable_ddi = power_disable_ddi_tgl,
	.disable_all_ddi = power_disable_all_ddi_tgl,
	.pipe_powered = power_pipe_powered_tgl,
};

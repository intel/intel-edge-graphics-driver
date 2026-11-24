/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "hal.h"
#include "display/phy.h"
#include "display/power_platform.h"
#include "display/phy_platform.h"
#include "regs/cmn_display_regs.h"

struct gen12_procmon_entry
{
	u32 voltage_process_mask;
	u32 dw1;
	u32 dw9;
	u32 dw10;
};

static const struct gen12_procmon_entry gen12_procmon_table[] = {
	{GEN12_VOLTAGE_INFO_0_85V | GEN12_PROCESS_INFO_DOT_0, 0x00000000, 0x62AB67BB, 0x51914F96},
	{GEN12_VOLTAGE_INFO_0_95V | GEN12_PROCESS_INFO_DOT_0, 0x00000000, 0x86E172C7, 0x77CA5EAB},
	{GEN12_VOLTAGE_INFO_0_95V | GEN12_PROCESS_INFO_DOT_1, 0x00000000, 0x93F87FE1, 0x8AE871C5},
	{GEN12_VOLTAGE_INFO_1_05V | GEN12_PROCESS_INFO_DOT_0, 0x00000000, 0x98FA82DD, 0x89E46DC1},
	{GEN12_VOLTAGE_INFO_1_05V | GEN12_PROCESS_INFO_DOT_1, 0x00440000, 0x9A00AB25, 0x8AE38FF1},
};

struct gen12_dp_signal_level
{
	u8 swing_sel;
	u8 n_scalar;
	u8 cursor_coeff;
	u8 post_cursor_2;
	u8 post_cursor_1;
};

static const struct gen12_dp_signal_level gen12_dp_signal_levels[] = {
	{0xA, 0x35, 0x3F, 0x00, 0x00}, {0xA, 0x4F, 0x37, 0x00, 0x08}, {0xC, 0x71, 0x2F, 0x00, 0x10},
	{0x6, 0x7F, 0x2B, 0x00, 0x14}, {0xA, 0x4C, 0x3F, 0x00, 0x00}, {0xC, 0x73, 0x34, 0x00, 0x0B},
	{0x6, 0x7F, 0x2F, 0x00, 0x10}, {0xC, 0x6C, 0x3C, 0x00, 0x03}, {0x6, 0x7F, 0x35, 0x00, 0x0A},
	{0x6, 0x7F, 0x3F, 0x00, 0x00},
};

/**
 * gen12_calc_dpll_hdmi - Calculate Gen12 combo DPLL settings for HDMI
 * @pxl_clk_khz: Target pixel clock in kHz
 * @ref_khz: Effective DPLL reference clock in kHz, nonzero
 * @div_frac: Halve the DCO fraction for a 38.4 MHz reference
 * @cfgcr0_out: Receives the DCO configuration register value
 * @cfgcr1_out: Receives the divider configuration register value
 *
 * Selects the divider placing the DCO closest to the middle of its
 * supported range.
 *
 * Return: 0 on success, -EINVAL if no valid divider exists.
 */
static int gen12_calc_dpll_hdmi(u32 pxl_clk_khz, u32 ref_khz, bool div_frac, u32 *cfgcr0_out, u32 *cfgcr1_out)
{
	static const int dividers[] = {
		2,	4,	6,	8,	10, 12, 14, 16, 18, 20, 24, 28, 30, 32, 36, 40,	 42,  44, 48, 50, 52, 54, 56,
		60, 64, 66, 68, 70, 72, 76, 78, 80, 84, 88, 90, 92, 96, 98, 100, 102, 3,  5,  7,  9,  15, 21,
	};
	const u32 dco_min = 7998000;
	const u32 dco_max = 10000000;
	const u32 dco_mid = (dco_min + dco_max) / 2;
	u32 afe_khz = pxl_clk_khz * 5;
	u32 best_dco = 0;
	u32 best_centrality = ~0U;
	u32 dco_integer = 0;
	u32 dco_fraction = 0;
	u64 dco_fixed = 0;
	int best_div = 0;
	int pdiv = 0;
	int qdiv = 0;
	int kdiv = 0;
	int index = 0;

	for (index = 0; index < ARRAY_SIZE(dividers); index++) {
		u32 dco = afe_khz * dividers[index];
		u32 centrality = dco > dco_mid ? dco - dco_mid : dco_mid - dco;

		if (dco >= dco_min && dco <= dco_max && centrality < best_centrality) {
			best_centrality = centrality;
			best_div = dividers[index];
			best_dco = dco;
		}
	}
	if (!best_div) {
		ERR("Gen12 DPLL: no valid divisor for pxl_clk=%u kHz\n", pxl_clk_khz);
		return -EINVAL;
	}

	if (best_div % 2 == 0) {
		if (best_div == 2) {
			pdiv = 2;
			qdiv = 1;
			kdiv = 1;
		} else if (best_div % 4 == 0) {
			pdiv = 2;
			qdiv = best_div / 4;
			kdiv = 2;
		} else if (best_div % 6 == 0) {
			pdiv = 3;
			qdiv = best_div / 6;
			kdiv = 2;
		} else if (best_div % 10 == 0) {
			pdiv = 5;
			qdiv = best_div / 10;
			kdiv = 2;
		} else {
			pdiv = 7;
			qdiv = best_div / 14;
			kdiv = 2;
		}
	} else if (best_div == 3 || best_div == 5 || best_div == 7) {
		pdiv = best_div;
		qdiv = 1;
		kdiv = 1;
	} else {
		pdiv = best_div / 3;
		qdiv = 1;
		kdiv = 3;
	}

	dco_fixed = ((u64)best_dco << 15) / ref_khz;
	dco_integer = dco_fixed >> 15;
	dco_fraction = dco_fixed & 0x7fff;
	if (div_frac) {
		dco_fraction = DIV_ROUND_CLOSEST(dco_fraction, 2);
	}

	*cfgcr0_out =
		GEN12_DPLL_CFGCR0_HDMI_MODE | ((dco_fraction & 0x7fff) << 10) | (dco_integer & GEN12_DPLL_CFGCR0_DCO_INT_MASK);
	*cfgcr1_out = GEN12_DPLL_CFGCR1_QDIV(qdiv) | (qdiv == 1 ? 0 : GEN12_DPLL_CFGCR1_QDIV_MODE);
	if (kdiv == 1) {
		*cfgcr1_out |= GEN12_DPLL_CFGCR1_KDIV_1;
	} else if (kdiv == 2) {
		*cfgcr1_out |= GEN12_DPLL_CFGCR1_KDIV_2;
	} else {
		*cfgcr1_out |= GEN12_DPLL_CFGCR1_KDIV_3;
	}
	if (pdiv == 2) {
		*cfgcr1_out |= GEN12_DPLL_CFGCR1_PDIV_2;
	} else if (pdiv == 3) {
		*cfgcr1_out |= GEN12_DPLL_CFGCR1_PDIV_3;
	} else if (pdiv == 5) {
		*cfgcr1_out |= GEN12_DPLL_CFGCR1_PDIV_5;
	} else {
		*cfgcr1_out |= GEN12_DPLL_CFGCR1_PDIV_7;
	}

	return 0;
}

/**
 * gen12_calc_dpll_dp - Calculate Gen12 combo DPLL settings for RBR, HBR or HBR2
 * @link_rate_khz: DP symbol clock in kHz (162000, 270000 or 540000)
 * @ref_khz: Effective DPLL reference clock in kHz (19200 or 24000)
 * @div_frac: Halve the DCO fraction for a 38.4 MHz reference
 * @cfgcr0_out: Receives the DCO configuration register value
 * @cfgcr1_out: Receives the divider configuration register value
 *
 * Return: 0 on success, -EINVAL for an unsupported link rate.
 */
static int gen12_calc_dpll_dp(u32 link_rate_khz, u32 ref_khz, bool div_frac, u32 *cfgcr0_out, u32 *cfgcr1_out)
{
	u32 dco_integer = 0;
	u32 dco_fraction = 0;
	u32 pdiv = GEN12_DPLL_CFGCR1_PDIV_3;
	u32 kdiv = GEN12_DPLL_CFGCR1_KDIV_1;

	switch (link_rate_khz) {
	case 162000:
		pdiv = GEN12_DPLL_CFGCR1_PDIV_5;
		kdiv = GEN12_DPLL_CFGCR1_KDIV_2;
		break;
	case 270000:
		kdiv = GEN12_DPLL_CFGCR1_KDIV_2;
		break;
	case 540000:
		break;
	default:
		ERR("Gen12 DPLL: unsupported DP link rate %u kHz\n", link_rate_khz);
		return -EINVAL;
	}

	if (ref_khz == 24000) {
		dco_integer = 0x151;
		dco_fraction = 0x4000;
	} else {
		dco_integer = 0x1A5;
		dco_fraction = 0x7000;
	}
	if (div_frac) {
		dco_fraction = DIV_ROUND_CLOSEST(dco_fraction, 2);
	}

	*cfgcr0_out = (dco_fraction << 10) | dco_integer;
	*cfgcr1_out = pdiv | kdiv;
	return 0;
}

/**
 * gen12_ref_clock_khz - Decode the effective combo DPLL reference clock
 * @dssm: DSSM register value containing the reference frequency selection
 *
 * Accounts for the internal divide-by-two applied to a 38.4 MHz reference.
 *
 * Return: Effective reference clock in kHz; unknown selections use 19200.
 */
static u32 gen12_ref_clock_khz(u32 dssm)
{
	switch (dssm & GEN12_DSSM_REF_FREQ_MASK) {
	case GEN12_DSSM_REF_FREQ_24:
		return 24000;
	case GEN12_DSSM_REF_FREQ_38_4:
		/* The combo PHY DPLL divides a 38.4 MHz reference by 2 internally. */
	case GEN12_DSSM_REF_FREQ_19_2:
	default:
		return 19200;
	}
}

/**
 * gen12_dco_fraction_div2_needed - Check whether the DCO fraction must be halved
 * @dssm: DSSM register value containing the reference frequency selection
 *
 * Display WA #22010492432: with a 38.4 MHz reference the DCO fraction programmed into
 * DPLL_CFGCR0 must be halved, for both DP and HDMI.  The dividers are still
 * calculated against the internally divided 19.2 MHz reference.
 *
 * Return: true for a 38.4 MHz reference, false otherwise.
 */
static bool gen12_dco_fraction_div2_needed(u32 dssm)
{
	return (dssm & GEN12_DSSM_REF_FREQ_MASK) == GEN12_DSSM_REF_FREQ_38_4;
}

/**
 * gen12_lane_power_down_mask - Build the unused combo PHY lane mask
 * @lane_count: Validated number of active lanes (1, 2, or 4)
 *
 * Return: CL_DW10 power-down bits for unused lanes, or zero for four lanes.
 */
static u32 gen12_lane_power_down_mask(u8 lane_count)
{
	switch (lane_count) {
	case 1:
		return GEN12_CL_DW10_PWR_DOWN_LN3 | GEN12_CL_DW10_PWR_DOWN_LN2 | GEN12_CL_DW10_PWR_DOWN_LN1;
	case 2:
		return GEN12_CL_DW10_PWR_DOWN_LN3 | GEN12_CL_DW10_PWR_DOWN_LN2;
	default:
		return 0;
	}
}

/**
 * dpll_route_tgl - Select a DPLL and ungate its clock to a combo DDI port
 * @dpll: Validated DPLL index (0 or 1)
 * @port: Validated combo DDI port number (0=A, 1=B, 2=C)
 */
static void dpll_route_tgl(u8 dpll, u8 port)
{
	u32 val = 0;

	hal_read_reg(GEN12_DPCLKA_CFGCR0, &val);
	val &= ~GEN12_DPCLKA_CLK_SEL_MASK(port);
	val |= GEN12_DPCLKA_CLK_SEL(dpll, port);
	hal_write_reg(GEN12_DPCLKA_CFGCR0, val);
	hal_read_reg(GEN12_DPCLKA_CFGCR0, &val);
	hal_write_reg(GEN12_DPCLKA_CFGCR0, val & ~GEN12_DPCLKA_CLK_OFF(port));
}

static int dpll_disable_tgl(u8 dpll);

/**
 * dpll_enable_tgl - Power, program, lock, and route a Gen12 combo DPLL
 * @iegd_dev: Device context; its platform descriptor bounds the port number
 * @dpll: DPLL index (0 or 1)
 * @cfgcr0: DCO configuration register value
 * @cfgcr1: Divider configuration register value
 * @port: Combo DDI port number (0=A, 1=B, 2=C)
 *
 * Attempts to disable the DPLL if power-up or lock acquisition fails.
 *
 * Return: 0 on success, -EINVAL for invalid input, or -ETIMEDOUT on timeout.
 */
static int dpll_enable_tgl(struct iegd_device *iegd_dev, u8 dpll, u32 cfgcr0, u32 cfgcr1, u8 port)
{
	static const u32 enable_regs[] = {GEN12_DPLL0_ENABLE, GEN12_DPLL1_ENABLE};
	static const u32 cfgcr0_regs[] = {GEN12_DPLL0_CFGCR0, GEN12_DPLL1_CFGCR0};
	static const u32 cfgcr1_regs[] = {GEN12_DPLL0_CFGCR1, GEN12_DPLL1_CFGCR1};
	u32 val = 0;
	int ret = 0;
	int index = 0;

	if (dpll >= ARRAY_SIZE(enable_regs) || port >= iegd_dev->platform_desc->num_ddi_ports) {
		ERR("Gen12 DPLL: invalid dpll=%u or port=%u\n", dpll, port);
		return -EINVAL;
	}

	hal_read_reg(enable_regs[dpll], &val);
	hal_write_reg(enable_regs[dpll], val & ~GEN12_DPLL_ENABLE_BIT);
	oal_udelay(200);
	hal_rmw_reg(enable_regs[dpll], 0, GEN12_DPLL_POWER_ENABLE);
	ret = hal_wait_for_set_reg(enable_regs[dpll], GEN12_DPLL_POWER_STATE, 1000);
	if (ret) {
		ERR("Gen12 DPLL%u power enable timeout\n", dpll);
		if (dpll_disable_tgl(dpll)) {
			ERR("Gen12 DPLL%u cleanup after power enable timeout failed\n", dpll);
		}
		return ret;
	}
	hal_write_reg(cfgcr0_regs[dpll], cfgcr0);
	hal_write_reg(cfgcr1_regs[dpll], cfgcr1);
	hal_rmw_reg(enable_regs[dpll], 0, GEN12_DPLL_ENABLE_BIT);

	for (index = 0; index < 200; index++) {
		hal_read_reg(enable_regs[dpll], &val);
		if (val & GEN12_DPLL_LOCK) {
			break;
		}
		oal_udelay(50);
	}
	if (!(val & GEN12_DPLL_LOCK)) {
		ERR("Gen12 DPLL%u lock timeout (ENABLE_REG=0x%08x)\n", dpll, val);
		if (dpll_disable_tgl(dpll)) {
			ERR("Gen12 DPLL%u cleanup after lock timeout failed\n", dpll);
		}
		return -ETIMEDOUT;
	}

	dpll_route_tgl(dpll, port);

	return 0;
}

/**
 * dpll_disable_tgl - Disable and power down a Gen12 combo DPLL
 * @dpll: DPLL index (0 or 1)
 *
 * Return: 0 on success, -EINVAL for an invalid index, or -ETIMEDOUT on timeout.
 */
static int dpll_disable_tgl(u8 dpll)
{
	static const u32 enable_regs[] = {GEN12_DPLL0_ENABLE, GEN12_DPLL1_ENABLE};
	u32 val = 0;
	int ret = 0;

	if (dpll >= ARRAY_SIZE(enable_regs)) {
		return -EINVAL;
	}

	hal_read_reg(enable_regs[dpll], &val);
	val &= ~GEN12_DPLL_ENABLE_BIT;
	hal_write_reg(enable_regs[dpll], val);
	ret = hal_wait_for_clear_reg(enable_regs[dpll], GEN12_DPLL_LOCK, 1000);
	if (ret) {
		ERR("Gen12 DPLL%u lock disable timed out\n", dpll);
	}

	hal_rmw_reg(enable_regs[dpll], GEN12_DPLL_POWER_ENABLE, 0);
	if (hal_wait_for_clear_reg(enable_regs[dpll], GEN12_DPLL_POWER_STATE, 1000)) {
		ERR("Gen12 DPLL%u power disable timed out\n", dpll);
		return -ETIMEDOUT;
	}

	return ret;
}

/**
 * dpll_hw_matches_tgl - Check whether a running DPLL has compatible settings
 * @dpll: DPLL index (0 or 1)
 * @cfgcr0: Required DCO configuration register value
 * @cfgcr1: Required divider configuration register value
 *
 * Return: true if powered, enabled, locked, and configured as requested.
 */
static bool dpll_hw_matches_tgl(u8 dpll, u32 cfgcr0, u32 cfgcr1)
{
	static const u32 enable_regs[] = {GEN12_DPLL0_ENABLE, GEN12_DPLL1_ENABLE};
	static const u32 cfgcr0_regs[] = {GEN12_DPLL0_CFGCR0, GEN12_DPLL1_CFGCR0};
	static const u32 cfgcr1_regs[] = {GEN12_DPLL0_CFGCR1, GEN12_DPLL1_CFGCR1};
	u32 val = 0;
	u32 current_cfgcr0 = 0;
	u32 current_cfgcr1 = 0;

	if (dpll >= ARRAY_SIZE(enable_regs)) {
		return false;
	}

	hal_read_reg(enable_regs[dpll], &val);
	if ((val & (GEN12_DPLL_ENABLE_BIT | GEN12_DPLL_POWER_STATE | GEN12_DPLL_LOCK)) !=
		(GEN12_DPLL_ENABLE_BIT | GEN12_DPLL_POWER_STATE | GEN12_DPLL_LOCK)) {
		return false;
	}

	hal_read_reg(cfgcr0_regs[dpll], &current_cfgcr0);
	hal_read_reg(cfgcr1_regs[dpll], &current_cfgcr1);
	return current_cfgcr0 == cfgcr0 && current_cfgcr1 == cfgcr1;
}

/**
 * dpll_acquire_tgl - Acquire a compatible shared or unused DPLL for a port
 * @iegd_dev: Device owning the DPLL allocation state
 * @port: Combo DDI port number (0=A, 1=B, 2=C)
 * @cfgcr0: Required DCO configuration register value
 * @cfgcr1: Required divider configuration register value
 *
 * Reuses matching BIOS clocks without taking hardware ownership. Tracks
 * each port using a DPLL and rejects incompatible shared clock changes.
 *
 * Return: 0 on success, -EINVAL for invalid input, -EBUSY for a clock
 * conflict, or a negative error code if DPLL enable fails.
 */
static int dpll_acquire_tgl(struct iegd_device *iegd_dev, u8 port, u32 cfgcr0, u32 cfgcr1)
{
	struct iegd_tgl_dpll_state *state = NULL;
	u8 port_bit = 0;
	u8 preferred_dpll = 0;
	int dpll = -1;
	int index = 0;
	int ret = 0;

	if (!iegd_dev || port >= iegd_dev->platform_desc->num_ddi_ports) {
		return -EINVAL;
	}

	port_bit = BIT(port);
	preferred_dpll = port == 0 ? 0 : 1;
	for (index = 0; index < ARRAY_SIZE(iegd_dev->tgl_dpll); index++) {
		if (iegd_dev->tgl_dpll[index].port_mask & port_bit) {
			dpll = index;
			break;
		}
	}

	if (dpll < 0) {
		for (index = 0; index < ARRAY_SIZE(iegd_dev->tgl_dpll); index++) {
			state = &iegd_dev->tgl_dpll[index];
			if (state->port_mask && state->cfgcr0 == cfgcr0 && state->cfgcr1 == cfgcr1) {
				dpll = index;
				break;
			}
		}
	}

	if (dpll < 0) {
		for (index = 0; index < ARRAY_SIZE(iegd_dev->tgl_dpll); index++) {
			if (!iegd_dev->tgl_dpll[index].port_mask && dpll_hw_matches_tgl(index, cfgcr0, cfgcr1)) {
				dpll = index;
				break;
			}
		}
	}

	if (dpll < 0) {
		if (!iegd_dev->tgl_dpll[preferred_dpll].port_mask) {
			dpll = preferred_dpll;
		} else {
			index = preferred_dpll == 0 ? 1 : 0;
			if (!iegd_dev->tgl_dpll[index].port_mask) {
				dpll = index;
			}
		}
	}

	if (dpll < 0) {
		ERR("Gen12 DPLL: no compatible clock available for port %u\n", port);
		return -EBUSY;
	}

	state = &iegd_dev->tgl_dpll[dpll];
	if (state->port_mask) {
		if (state->port_mask & port_bit) {
			if (state->port_mask != port_bit && (state->cfgcr0 != cfgcr0 || state->cfgcr1 != cfgcr1)) {
				ERR("Gen12 DPLL%u is shared by incompatible port clocks\n", dpll);
				return -EBUSY;
			}
			if (state->cfgcr0 == cfgcr0 && state->cfgcr1 == cfgcr1) {
				dpll_route_tgl(dpll, port);
				return 0;
			}
			ret = dpll_enable_tgl(iegd_dev, dpll, cfgcr0, cfgcr1, port);
			if (ret) {
				return ret;
			}
			state->cfgcr0 = cfgcr0;
			state->cfgcr1 = cfgcr1;
			state->driver_owned = true;
			return 0;
		}

		if (state->cfgcr0 != cfgcr0 || state->cfgcr1 != cfgcr1) {
			ERR("Gen12 DPLL%u cannot serve a conflicting port clock\n", dpll);
			return -EBUSY;
		}
		state->port_mask |= port_bit;
		dpll_route_tgl(dpll, port);
		return 0;
	}

	if (dpll_hw_matches_tgl(dpll, cfgcr0, cfgcr1)) {
		state->driver_owned = false;
		dpll_route_tgl(dpll, port);
	} else {
		ret = dpll_enable_tgl(iegd_dev, dpll, cfgcr0, cfgcr1, port);
		if (ret) {
			return ret;
		}
		state->driver_owned = true;
	}
	state->cfgcr0 = cfgcr0;
	state->cfgcr1 = cfgcr1;
	state->port_mask = port_bit;
	return 0;
}

/**
 * dpll_release_tgl - Release a port's claim on a Gen12 combo DPLL
 * @iegd_dev: Device owning the DPLL allocation state
 * @dpll: DPLL index (0 or 1)
 * @port: Combo DDI port number (0=A, 1=B, 2=C)
 *
 * Disables only driver-owned clocks after their final port releases them.
 */
static void dpll_release_tgl(struct iegd_device *iegd_dev, u8 dpll, u8 port)
{
	struct iegd_tgl_dpll_state *state = NULL;
	u8 port_bit = BIT(port);

	if (!iegd_dev || dpll >= ARRAY_SIZE(iegd_dev->tgl_dpll) || port >= iegd_dev->platform_desc->num_ddi_ports) {
		return;
	}

	state = &iegd_dev->tgl_dpll[dpll];
	if (!(state->port_mask & port_bit)) {
		return;
	}
	state->port_mask &= ~port_bit;
	if (state->port_mask || !state->driver_owned) {
		return;
	}
	if (dpll_disable_tgl(dpll)) {
		ERR("Gen12 DPLL%u disable failed during final release\n", dpll);
	}
	state->cfgcr0 = 0;
	state->cfgcr1 = 0;
	state->driver_owned = false;
}

/**
 * gen12_init_phy_compensation - Initialize a combo PHY's compensation state
 * @port: Combo PHY number (0=A, 1=B, 2=C)
 *
 * Preserves initialized PHYs because PHY A supplies the compensation reference
 * for PHYs B and C and may already be serving another active port.
 */
static void gen12_init_phy_compensation(u8 port)
{
	const struct gen12_procmon_entry *procmon = &gen12_procmon_table[0];
	u32 val = 0;
	u32 corner = 0;
	int index = 0;

	hal_read_reg(GEN12_PORT_COMP_DW0(port), &val);
	if (val & GEN12_COMP_INIT) {
		return;
	}

	hal_read_reg(GEN12_PORT_TX_DW8_LN0(port), &val);
	val &= ~GEN12_TX_DW8_ODCC_CLK_DIV_SEL_MASK;
	val |= GEN12_TX_DW8_ODCC_CLK_SEL | GEN12_TX_DW8_ODCC_CLK_DIV_SEL_DIV2;
	hal_write_reg(GEN12_PORT_TX_DW8_GRP(port), val);

	hal_read_reg(GEN12_PORT_PCS_DW1_LN0(port), &val);
	val &= ~GEN12_DCC_MODE_SELECT_MASK;
	hal_write_reg(GEN12_PORT_PCS_DW1_GRP(port), val | GEN12_RUN_DCC_ONCE);

	hal_read_reg(GEN12_PORT_COMP_DW3(port), &corner);
	corner &= GEN12_VOLTAGE_INFO_MASK | GEN12_PROCESS_INFO_MASK;
	for (index = 0; index < ARRAY_SIZE(gen12_procmon_table); index++) {
		if (gen12_procmon_table[index].voltage_process_mask == corner) {
			procmon = &gen12_procmon_table[index];
			break;
		}
	}
	hal_read_reg(GEN12_PORT_COMP_DW1(port), &val);
	val &= ~GEN12_COMP_DW1_PROCMON_MASK;
	hal_write_reg(GEN12_PORT_COMP_DW1(port), val | procmon->dw1);
	hal_write_reg(GEN12_PORT_COMP_DW9(port), procmon->dw9);
	hal_write_reg(GEN12_PORT_COMP_DW10(port), procmon->dw10);

	if (port == 0) {
		hal_read_reg(GEN12_PORT_COMP_DW8(port), &val);
		hal_write_reg(GEN12_PORT_COMP_DW8(port), val | GEN12_IREFGEN);
	}
	hal_read_reg(GEN12_PORT_COMP_DW0(port), &val);
	hal_write_reg(GEN12_PORT_COMP_DW0(port), val | GEN12_COMP_INIT);
	hal_read_reg(GEN12_PORT_CL_DW5(port), &val);
	hal_write_reg(GEN12_PORT_CL_DW5(port), val | GEN12_CL_DW5_CL_POWER_DOWN_ENABLE);
}

/**
 * phy_pre_init_tgl - Initialize combo PHY compensation before power wells
 * @iegd_dev: Device context; its platform descriptor gives the number of DDI ports
 *
 * Return: 0.
 */
static int phy_pre_init_tgl(struct iegd_device *iegd_dev)
{
	unsigned int port = 0;

	for (port = 0; port < iegd_dev->platform_desc->num_ddi_ports; port++) {
		gen12_init_phy_compensation((u8)port);
	}

	return 0;
}

/**
 * phy_init_tgl - Initialize the TGL combo PHY and acquire its display clock
 * @config: Device, port, protocol, clock, and lane configuration
 *
 * Initializes PHY A's shared compensation reference before the requested PHY
 * and powers down unused transmit lanes.
 *
 * Return: 0 on success, negative error code for invalid configuration,
 * unavailable clocks, or a DPLL timeout.
 */
static int phy_init_tgl(const struct phy_config *config)
{
	u32 val = 0;
	u32 cfgcr0 = 0;
	u32 cfgcr1 = 0;
	u32 dssm = 0;
	int ret = 0;

	if (!config || !config->device || config->port >= config->device->platform_desc->num_ddi_ports ||
		(config->lane_count != 1 && config->lane_count != 2 && config->lane_count != 4) ||
		(!config->is_dp && config->lane_count != 4)) {
		ERR("Gen12 Combo PHY supports DP with one, two, or four lanes and four-lane HDMI on ports A-C\n");
		return -EINVAL;
	}

	hal_read_reg(GEN12_DSSM, &dssm);
	if (config->is_dp) {
		ret = gen12_calc_dpll_dp(config->link_rate, gen12_ref_clock_khz(dssm), gen12_dco_fraction_div2_needed(dssm),
								 &cfgcr0, &cfgcr1);
	} else {
		ret = gen12_calc_dpll_hdmi(config->pxl_clk_khz, gen12_ref_clock_khz(dssm), gen12_dco_fraction_div2_needed(dssm),
								   &cfgcr0, &cfgcr1);
	}
	if (ret) {
		return ret;
	}

	ret = dpll_acquire_tgl(config->device, config->port, cfgcr0, cfgcr1);
	if (ret) {
		return ret;
	}

	gen12_init_phy_compensation(0);
	if (config->port != 0) {
		gen12_init_phy_compensation(config->port);
	}
	hal_read_reg(GEN12_PORT_CL_DW10(config->port), &val);
	val &= ~GEN12_CL_DW10_PWR_DOWN_ALL;
	val |= gen12_lane_power_down_mask(config->lane_count);
	hal_write_reg(GEN12_PORT_CL_DW10(config->port), val);

	return 0;
}

/**
 * gen12_dp_vs_pe_to_index - Map DP training levels to a Gen12 signal entry
 * @voltage_swing: Requested voltage swing level (0-3)
 * @pre_emphasis: Requested pre-emphasis level (0-3)
 *
 * Return: Signal-table index; invalid pairs use maximum swing without
 * pre-emphasis (index 9).
 */
static int gen12_dp_vs_pe_to_index(u8 voltage_swing, u8 pre_emphasis)
{
	static const int level_index[4][4] = {
		{0, 1, 2, 3},
		{4, 5, 6, -1},
		{7, 8, -1, -1},
		{9, -1, -1, -1},
	};

	if (voltage_swing > 3 || pre_emphasis > 3 || level_index[voltage_swing][pre_emphasis] < 0) {
		return 9;
	}
	return level_index[voltage_swing][pre_emphasis];
}

/**
 * phy_dp_set_signal_levels_tgl - Program combo PHY DP training signal levels
 * @iegd_dev: Device context; its platform descriptor bounds the port number
 * @port: Combo DDI port number (0=A, 1=B, 2=C)
 * @voltage_swing: Requested voltage swing level (0-3)
 * @pre_emphasis: Requested pre-emphasis level (0-3)
 * @lane_count: Number of active lanes (1, 2, or 4)
 * @link_rate_khz: DP symbol clock in kHz (162000, 270000 or 540000)
 *
 * Return: 0 on success, -EINVAL for an invalid port, lane count, or link rate.
 */
static int phy_dp_set_signal_levels_tgl(struct iegd_device *iegd_dev, u8 port, u8 voltage_swing, u8 pre_emphasis,
										u8 lane_count, u32 link_rate_khz)
{
	const struct gen12_dp_signal_level *level = NULL;
	u32 val = 0;
	int lane = 0;

	if (port >= iegd_dev->platform_desc->num_ddi_ports || (lane_count != 1 && lane_count != 2 && lane_count != 4) ||
		(link_rate_khz != 162000 && link_rate_khz != 270000 && link_rate_khz != 540000)) {
		return -EINVAL;
	}

	level = &gen12_dp_signal_levels[gen12_dp_vs_pe_to_index(voltage_swing, pre_emphasis)];
	hal_read_reg(GEN12_PORT_PCS_DW1_LN0(port), &val);
	hal_write_reg(GEN12_PORT_PCS_DW1_GRP(port), val | GEN12_PCS_DW1_COMMON_KEEPER_EN);

	hal_read_reg(GEN12_PORT_TX_DW5_LN(port, 0), &val);
	val &= ~(GEN12_TX_DW5_SCALING_MODE_MASK | GEN12_TX_DW5_RTERM_MASK | GEN12_TX_DW5_TRAINING_EN |
			 GEN12_TX_DW5_TAP2_DISABLE | GEN12_TX_DW5_CURSOR_PROGRAM | GEN12_TX_DW5_COEFF_POLARITY);
	val |= GEN12_TX_DW5_SCALING_MODE(2) | GEN12_TX_DW5_RTERM(6) | GEN12_TX_DW5_TAP3_DISABLE;
	hal_write_reg(GEN12_PORT_TX_DW5_GRP(port), val);

	for (lane = 0; lane < 4; lane++) {
		hal_read_reg(GEN12_PORT_TX_DW2_LN(port, lane), &val);
		val &=
			~(GEN12_TX_DW2_SWING_SEL_UPPER_MASK | GEN12_TX_DW2_SWING_SEL_LOWER_MASK | GEN12_TX_DW2_RCOMP_SCALAR_MASK);
		val |= GEN12_TX_DW2_SWING_SEL_UPPER(level->swing_sel) | GEN12_TX_DW2_SWING_SEL_LOWER(level->swing_sel) |
			   GEN12_TX_DW2_RCOMP_SCALAR(0x98);
		hal_write_reg(GEN12_PORT_TX_DW2_LN(port, lane), val);

		hal_read_reg(GEN12_PORT_TX_DW4_LN(port, lane), &val);
		val &= ~(GEN12_TX_DW4_POST_CURSOR_1_MASK | GEN12_TX_DW4_POST_CURSOR_2_MASK | GEN12_TX_DW4_CURSOR_COEFF_MASK);
		val |= GEN12_TX_DW4_POST_CURSOR_1(level->post_cursor_1) | GEN12_TX_DW4_POST_CURSOR_2(level->post_cursor_2) |
			   GEN12_TX_DW4_CURSOR_COEFF(level->cursor_coeff);
		if (link_rate_khz <= 600000 && (lane_count == 4 ? lane >= 1 : lane == 1 || lane == 2)) {
			val |= GEN12_TX_DW4_LOADGEN_SELECT;
		} else {
			val &= ~GEN12_TX_DW4_LOADGEN_SELECT;
		}
		hal_write_reg(GEN12_PORT_TX_DW4_LN(port, lane), val);

		hal_read_reg(GEN12_PORT_TX_DW7_LN(port, lane), &val);
		val &= ~GEN12_TX_DW7_N_SCALAR_MASK;
		val |= GEN12_TX_DW7_N_SCALAR(level->n_scalar);
		hal_write_reg(GEN12_PORT_TX_DW7_LN(port, lane), val);
	}

	hal_read_reg(GEN12_PORT_TX_DW5_LN(port, 0), &val);
	hal_write_reg(GEN12_PORT_TX_DW5_GRP(port), val | GEN12_TX_DW5_TRAINING_EN);
	return 0;
}

/**
 * phy_disable_tgl - Gate a combo PHY's port clock and release its DPLL
 * @iegd_dev: Device owning the DPLL allocation state
 * @port: Combo DDI port number (0=A, 1=B, 2=C)
 *
 * Gates the port clock before releasing its DPLL reference. Leaves compensation
 * enabled because PHY A supplies the shared reference for PHYs B and C.
 */
static void phy_disable_tgl(struct iegd_device *iegd_dev, u8 port)
{
	u32 val = 0;
	int dpll = 0;

	if (!iegd_dev || port >= iegd_dev->platform_desc->num_ddi_ports) {
		return;
	}
	hal_read_reg(GEN12_DPCLKA_CFGCR0, &val);
	hal_write_reg(GEN12_DPCLKA_CFGCR0, val | GEN12_DPCLKA_CLK_OFF(port));
	for (dpll = 0; dpll < ARRAY_SIZE(iegd_dev->tgl_dpll); dpll++) {
		if (iegd_dev->tgl_dpll[dpll].port_mask & BIT(port)) {
			dpll_release_tgl(iegd_dev, dpll, port);
			break;
		}
	}
}

const struct iegd_display_phy_ops iegd_display_phy_tgl_ops = {
	.phy_pre_init = phy_pre_init_tgl,
	.phy_init = phy_init_tgl,
	.phy_dp_set_signal_levels = phy_dp_set_signal_levels_tgl,
	.phy_disable = phy_disable_tgl,
};

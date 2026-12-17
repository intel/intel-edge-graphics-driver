/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 *
 * Tiger Lake Dekel (DKL) PHY for a DDI wired straight to a DisplayPort connector, DisplayPort only.
 *
 * Follows i915: icl_calc_mg_pll_state(is_dkl) / dkl_pll_write / mg_pll_enable
 * (intel_dpll_mgr.c), tgl_dkl_phy_set_signal_levels and icl_program_mg_dp_mode
 * (intel_ddi.c), and the TGL DKL buffer translation tables
 * (intel_ddi_buf_trans.c).  The Dekel PHY is reached through a 4 KiB window
 * per PHY whose bank is selected in HIP_INDEX.
 */

#include "oal.h"
#include "hal.h"
#include "display/phy.h"
#include "display/phy_platform.h"
#include "display/tgl_phy.h"
#include "regs/cmn_display_regs.h"

#if IEGD_ENABLE_TGL_DKL

#define DKL_ALL_ONES 0xffffffffu

/** Precomputed Dekel PLL register values (the "hw state" of i915). */
struct dkl_pll_state
{
	u32 refclkin_ctl;
	u32 coreclkctl1;
	u32 hsclkctl;
	u32 div0;
	u32 div1;
	u32 ssc;
	u32 bias;
	u32 tdc_coldst_bias;
};

/** Drive levels of one DKL buffer-translation entry. */
struct dkl_trans_entry
{
	u8 vswing;
	u8 preshoot;
	u8 de_emphasis;
};

/* TGL DKL DP translation tables: VS 0..3 x PE 0..3, ten entries (see gen12_dp_vs_pe_to_index). */
static const struct dkl_trans_entry dkl_trans_dp_hbr[] = {
	{0x7, 0x0, 0x00}, {0x5, 0x0, 0x05}, {0x2, 0x0, 0x0B}, {0x0, 0x0, 0x18}, {0x5, 0x0, 0x00},
	{0x2, 0x0, 0x08}, {0x0, 0x0, 0x14}, {0x2, 0x0, 0x00}, {0x0, 0x0, 0x0B}, {0x0, 0x0, 0x00},
};

static const struct dkl_trans_entry dkl_trans_dp_hbr2[] = {
	{0x7, 0x0, 0x00}, {0x5, 0x0, 0x05}, {0x2, 0x0, 0x0B}, {0x0, 0x0, 0x19}, {0x5, 0x0, 0x00},
	{0x2, 0x0, 0x08}, {0x0, 0x0, 0x14}, {0x2, 0x0, 0x00}, {0x0, 0x0, 0x0B}, {0x0, 0x0, 0x00},
};

/* Ports this driver has brought up; teardown leaves every other port untouched. */
static bool dkl_active[TGL_NUM_TC_PORTS];

/**
 * dkl_reg_addr - MMIO address of a Dekel register, selecting its bank first
 * @tc: Dekel port index (0 = DDI 3)
 * @off: Dekel offset with the bank index in bits 15:12
 *
 * Selecting the bank is a read-modify-write of this PHY's byte in HIP_INDEX,
 * so other PHYs' banks sharing the register are preserved.
 *
 * Return: MMIO offset to access.
 */
static u32 dkl_reg_addr(u8 tc, u32 off)
{
	hal_rmw_reg(GEN12_HIP_INDEX_REG(tc), GEN12_HIP_INDEX_MASK(tc), GEN12_HIP_INDEX_VAL(tc, GEN12_DKL_BANK_IDX(off)));
	return GEN12_DKL_PHY_BASE(tc) + GEN12_DKL_BANK_OFFSET(off);
}

static u32 dkl_read(u8 tc, u32 off)
{
	u32 val = 0;

	hal_read_reg(dkl_reg_addr(tc, off), &val);
	return val;
}

static void dkl_write(u8 tc, u32 off, u32 val) { hal_write_reg(dkl_reg_addr(tc, off), val); }

static void dkl_rmw(u8 tc, u32 off, u32 clear, u32 set)
{
	u32 val = dkl_read(tc, off);

	dkl_write(tc, off, (val & ~clear) | set);
}

/** Offset of a per-lane register: lane 1 sits one bank (0x1000) above lane 0. */
static u32 dkl_lane_off(u32 ln0_off, u8 lane) { return ln0_off + ((u32)lane * GEN12_DKL_LN_STRIDE); }

int tgl_dkl_wait_uc_health(u8 port)
{
	u8 tc = (u8)GEN12_TC_PORT(port);
	u32 val = 0;
	int index = 0;

	if (!tgl_port_is_tc(port) || tc >= TGL_NUM_TC_PORTS) {
		return -EINVAL;
	}

	for (index = 0; index < 10; index++) {
		val = dkl_read(tc, GEN12_DKL_CMN_UC_DW27);
		if (val == DKL_ALL_ONES) {
			return -EIO;
		}
		if (val & GEN12_DKL_CMN_UC_DW27_UC_HEALTH) {
			return 0;
		}
		oal_udelay(100);
	}
	IEGD_WARN("iegd: TGL TC%u Dekel uC did not report healthy\n", tc + 1);
	return -ETIMEDOUT;
}

/**
 * dkl_ref_clock_khz - Decode the display reference clock from DSSM
 * @dssm: DSSM register value
 *
 * Unlike the combo DPLL, the Dekel PLL uses the real reference, including 38.4 MHz.
 *
 * Return: 19200, 24000 or 38400; 0 for an unknown selection.
 */
static u32 dkl_ref_clock_khz(u32 dssm)
{
	switch (dssm & GEN12_DSSM_REF_FREQ_MASK) {
	case GEN12_DSSM_REF_FREQ_24:
		return 24000;
	case GEN12_DSSM_REF_FREQ_19_2:
		return 19200;
	case GEN12_DSSM_REF_FREQ_38_4:
		return 38400;
	default:
		return 0;
	}
}

/**
 * dkl_find_divisors - Pick the HS/DS dividers placing the DCO in range
 * @clock_khz: Port clock (DP link symbol clock) in kHz
 * @is_dp: true for DisplayPort
 * @target_dco_khz: Receives the DCO frequency
 * @state: Receives the clock-top register values
 *
 * Return: 0 on success, -EINVAL if no divider pair fits.
 */
static int dkl_find_divisors(u32 clock_khz, bool is_dp, u32 *target_dco_khz, struct dkl_pll_state *state)
{
	static const u8 div1_vals[] = {7, 5, 3, 2};
	const u32 dco_min = is_dp ? 8100000 : 7992000;
	const u32 dco_max = is_dp ? 8100000 : 10000000;
	unsigned int i = 0;
	int div2 = 0;

	for (i = 0; i < ARRAY_SIZE(div1_vals); i++) {
		u32 div1 = div1_vals[i];

		for (div2 = 10; div2 > 0; div2--) {
			u32 dco = div1 * (u32)div2 * clock_khz * 5;
			u32 a_divratio = 5;
			u32 tlinedrv = 0;
			u32 hsdiv = 0;

			if (dco < dco_min || dco > dco_max) {
				continue;
			}

			if (div2 >= 2) {
				a_divratio = is_dp ? 10 : 5;
				tlinedrv = 1; /* Dekel; the MG PHY of ICL uses 2 */
			}

			switch (div1) {
			case 3:
				hsdiv = GEN12_DKL_HSCLKCTL_HSDIV_RATIO_3;
				break;
			case 5:
				hsdiv = GEN12_DKL_HSCLKCTL_HSDIV_RATIO_5;
				break;
			case 7:
				hsdiv = GEN12_DKL_HSCLKCTL_HSDIV_RATIO_7;
				break;
			default:
				hsdiv = GEN12_DKL_HSCLKCTL_HSDIV_RATIO_2;
				break;
			}

			*target_dco_khz = dco;
			state->refclkin_ctl = GEN12_DKL_REFCLKIN_CTL_OD_2_MUX(1);
			state->coreclkctl1 = GEN12_DKL_CORECLKCTL1_A_DIVRATIO(a_divratio);
			state->hsclkctl = GEN12_DKL_HSCLKCTL_TLINEDRV_CLKSEL(tlinedrv) |
							  GEN12_DKL_HSCLKCTL_CORE_INPUTSEL(is_dp ? 0 : 1) | hsdiv |
							  GEN12_DKL_HSCLKCTL_DSDIV_RATIO((u32)div2);
			return 0;
		}
	}

	return -EINVAL;
}

/**
 * dkl_calc_pll - Compute the Dekel PLL register values for a port clock
 * @clock_khz: Port clock in kHz
 * @is_dp: true for DisplayPort
 * @refclk_khz: Display reference clock in kHz (19200, 24000 or 38400)
 * @state: Receives the register values
 *
 * Integer form of i915 icl_calc_mg_pll_state() for DKL, without spread spectrum.
 *
 * Return: 0 on success, -EINVAL if the clock cannot be generated.
 */
static int dkl_calc_pll(u32 clock_khz, bool is_dp, u32 refclk_khz, struct dkl_pll_state *state)
{
	const u32 m1div = 2;
	u32 dco_khz = 0;
	u32 m2div_den = 0;
	u32 m2div_int = 0;
	u32 m2div_rem = 0;
	u32 m2div_frac = 0;
	u32 iref_ndiv = 0;
	u32 iref_trim = 0;
	u32 prop_coeff = 0;
	u32 int_coeff = 0;
	u32 tdc_targetcnt = 0;
	u32 feedfwgain = 0;
	int ret = 0;

	memset(state, 0, sizeof(*state));
	if (!refclk_khz) {
		return -EINVAL;
	}

	ret = dkl_find_divisors(clock_khz, is_dp, &dco_khz, state);
	if (ret) {
		return ret;
	}

	m2div_den = refclk_khz * m1div;
	m2div_int = dco_khz / m2div_den;
	if (m2div_int > 255) {
		return -EINVAL;
	}
	m2div_rem = dco_khz % m2div_den;
	m2div_frac = (u32)(((u64)m2div_rem << 22) / m2div_den);

	switch (refclk_khz) {
	case 19200:
		iref_ndiv = 1;
		iref_trim = 28;
		break;
	case 24000:
		iref_ndiv = 1;
		iref_trim = 25;
		break;
	case 38400:
		iref_ndiv = 2;
		iref_trim = 28;
		break;
	default:
		return -EINVAL;
	}

	/* tdc_targetcnt = int(2 / (3e-6 * 8 * 50 * 1.1) / refclk_mhz + 0.5), rearranged to integers. */
	tdc_targetcnt = (2u * 1000u * 100000u * 10u / (132u * refclk_khz) + 5u) / 10u;
	feedfwgain = m2div_rem > 0 ? m1div * 1000000u * 100u / (dco_khz * 3u / 10u) : 0;

	if (dco_khz >= 9000000) {
		prop_coeff = 5;
		int_coeff = 10;
	} else {
		prop_coeff = 4;
		int_coeff = 8;
	}

	state->div0 = GEN12_DKL_PLL_DIV0_INTEG_COEFF(int_coeff) | GEN12_DKL_PLL_DIV0_PROP_COEFF(prop_coeff) |
				  GEN12_DKL_PLL_DIV0_FBPREDIV(m1div) | GEN12_DKL_PLL_DIV0_FBDIV_INT(m2div_int);
	state->div1 = GEN12_DKL_PLL_DIV1_IREF_TRIM(iref_trim) | GEN12_DKL_PLL_DIV1_TDC_TARGET_CNT(tdc_targetcnt);
	state->ssc =
		GEN12_DKL_PLL_SSC_IREF_NDIV_RATIO(iref_ndiv) | GEN12_DKL_PLL_SSC_STEP_LEN(0) | GEN12_DKL_PLL_SSC_STEP_NUM(4);
	state->bias = (m2div_frac ? GEN12_DKL_PLL_BIAS_FRAC_EN_H : 0) | GEN12_DKL_PLL_BIAS_FBDIV_FRAC(m2div_frac);
	state->tdc_coldst_bias = GEN12_DKL_PLL_TDC_SSC_STEP_SIZE(0) | GEN12_DKL_PLL_TDC_FEED_FWD_GAIN(feedfwgain);
	return 0;
}

/**
 * dkl_pll_write - Program the Dekel PLL registers (all read-modify-write)
 * @tc: Dekel port index (0 = DDI 3)
 * @state: Register values from dkl_calc_pll()
 */
static void dkl_pll_write(u8 tc, const struct dkl_pll_state *state)
{
	dkl_rmw(tc, GEN12_DKL_REFCLKIN_CTL, GEN12_DKL_REFCLKIN_CTL_OD_2_MUX_MASK, state->refclkin_ctl);
	dkl_rmw(tc, GEN12_DKL_CLKTOP2_CORECLKCTL1, GEN12_DKL_CORECLKCTL1_A_DIVRATIO_MASK, state->coreclkctl1);
	dkl_rmw(tc, GEN12_DKL_CLKTOP2_HSCLKCTL,
			GEN12_DKL_HSCLKCTL_TLINEDRV_CLKSEL_MASK | GEN12_DKL_HSCLKCTL_CORE_INPUTSEL_MASK |
				GEN12_DKL_HSCLKCTL_HSDIV_RATIO_MASK | GEN12_DKL_HSCLKCTL_DSDIV_RATIO_MASK,
			state->hsclkctl);
	dkl_rmw(tc, GEN12_DKL_PLL_DIV0, GEN12_DKL_PLL_DIV0_MASK, state->div0);
	dkl_rmw(tc, GEN12_DKL_PLL_DIV1, GEN12_DKL_PLL_DIV1_IREF_TRIM_MASK | GEN12_DKL_PLL_DIV1_TDC_TARGET_CNT_MASK,
			state->div1);
	dkl_rmw(tc, GEN12_DKL_PLL_SSC,
			GEN12_DKL_PLL_SSC_IREF_NDIV_RATIO_MASK | GEN12_DKL_PLL_SSC_STEP_LEN_MASK | GEN12_DKL_PLL_SSC_STEP_NUM_MASK |
				GEN12_DKL_PLL_SSC_EN,
			state->ssc);
	dkl_rmw(tc, GEN12_DKL_PLL_BIAS, GEN12_DKL_PLL_BIAS_FRAC_EN_H | GEN12_DKL_PLL_BIAS_FBDIV_FRAC_MASK, state->bias);
	dkl_rmw(tc, GEN12_DKL_PLL_TDC_COLDST_BIAS,
			GEN12_DKL_PLL_TDC_SSC_STEP_SIZE_MASK | GEN12_DKL_PLL_TDC_FEED_FWD_GAIN_MASK, state->tdc_coldst_bias);
	(void)dkl_read(tc, GEN12_DKL_PLL_TDC_COLDST_BIAS); /* posting read */
}

/**
 * dkl_pll_disable - Disable and power down a Dekel PLL
 * @tc: Dekel port index (0 = DDI 3)
 *
 * Return: 0 on success, -ETIMEDOUT if the PLL does not unlock or power down.
 */
static int dkl_pll_disable(u8 tc)
{
	const u32 reg = GEN12_MG_PLL_ENABLE(tc);
	int ret = 0;

	hal_rmw_reg(reg, GEN12_DPLL_ENABLE_BIT, 0);
	if (hal_wait_for_clear_reg(reg, GEN12_DPLL_LOCK, 1000)) {
		ERR("iegd: TGL TC%u PLL did not unlock\n", tc + 1);
		ret = -ETIMEDOUT;
	}
	hal_rmw_reg(reg, GEN12_DPLL_POWER_ENABLE, 0);
	if (hal_wait_for_clear_reg(reg, GEN12_DPLL_POWER_STATE, 1000)) {
		ERR("iegd: TGL TC%u PLL did not power down\n", tc + 1);
		ret = -ETIMEDOUT;
	}
	return ret;
}

/**
 * dkl_pll_enable - Power, program and lock a Dekel PLL
 * @tc: Dekel port index (0 = DDI 3)
 * @state: Register values from dkl_calc_pll()
 *
 * Any PLL state left by firmware is torn down first, because a running PLL
 * must not be reprogrammed.  On failure the PLL is left disabled.
 *
 * Return: 0 on success, -ETIMEDOUT if a leftover PLL cannot be stopped or on
 * power-up or lock timeout.
 */
static int dkl_pll_enable(u8 tc, const struct dkl_pll_state *state)
{
	const u32 reg = GEN12_MG_PLL_ENABLE(tc);
	u32 val = 0;
	int ret = 0;

	hal_read_reg(reg, &val);
	if (val & (GEN12_DPLL_ENABLE_BIT | GEN12_DPLL_POWER_ENABLE)) {
		/* Stuck LOCK or POWER_STATE bits would satisfy the waits below, so do not go on. */
		ret = dkl_pll_disable(tc);
		if (ret) {
			return ret;
		}
	}

	hal_rmw_reg(reg, 0, GEN12_DPLL_POWER_ENABLE);
	if (hal_wait_for_set_reg(reg, GEN12_DPLL_POWER_STATE, 1000)) {
		ERR("iegd: TGL TC%u PLL power enable timed out\n", tc + 1);
		(void)dkl_pll_disable(tc);
		return -ETIMEDOUT;
	}

	dkl_pll_write(tc, state);

	hal_rmw_reg(reg, 0, GEN12_DPLL_ENABLE_BIT);
	if (hal_wait_for_set_reg(reg, GEN12_DPLL_LOCK, 10000)) {
		hal_read_reg(reg, &val);
		ERR("iegd: TGL TC%u PLL lock timed out (ENABLE=0x%08x)\n", tc + 1, val);
		(void)dkl_pll_disable(tc);
		return -ETIMEDOUT;
	}
	return 0;
}

int tgl_dkl_phy_init(const struct phy_config *config)
{
	struct dkl_pll_state state;
	u32 dssm = 0;
	u8 port = 0;
	u8 tc = 0;
	bool was_active = false;
	int ret = 0;

	if (!config || !config->device || !tgl_port_is_tc(config->port) ||
		config->port >= config->device->platform_desc->num_ddi_ports ||
		GEN12_TC_PORT(config->port) >= TGL_NUM_TC_PORTS) {
		ERR("iegd: TGL Dekel PHY: invalid port\n");
		return -EINVAL;
	}
	if (!config->is_dp) {
		ERR("iegd: TGL Dekel PHY supports DisplayPort only\n");
		return -EOPNOTSUPP;
	}
	if (config->lane_count != 1 && config->lane_count != 2 && config->lane_count != 4) {
		ERR("iegd: TGL Dekel PHY: unsupported lane count %u\n", config->lane_count);
		return -EINVAL;
	}
	if (config->link_rate != 162000 && config->link_rate != 270000 && config->link_rate != 540000) {
		ERR("iegd: TGL Dekel PHY: unsupported DP link rate %u kHz\n", config->link_rate);
		return -EINVAL;
	}
	port = config->port;
	tc = (u8)GEN12_TC_PORT(port);
	was_active = dkl_active[tc];

	hal_read_reg(GEN12_DSSM, &dssm);
	ret = dkl_calc_pll(config->link_rate, true, dkl_ref_clock_khz(dssm), &state);
	if (ret) {
		ERR("iegd: TGL TC%u: no Dekel PLL settings for %u kHz (DSSM=0x%08x)\n", tc + 1, config->link_rate, dssm);
		return ret;
	}

	/* The PHY must be owned by display before any Dekel register is touched. */
	ret = tgl_tc_port_get(port, TGL_TC_USER_PHY);
	if (ret) {
		return ret;
	}
	ret = tgl_tc_port_set_lane_count(port, config->lane_count);
	if (ret) {
		goto err_put;
	}
	ret = tgl_dkl_wait_uc_health(port);
	if (ret == -EIO) {
		ERR("iegd: TGL TC%u Dekel PHY reads all-ones; not programming it\n", tc + 1);
		goto err_put;
	}

	ret = dkl_pll_enable(tc, &state);
	if (ret) {
		goto err_put;
	}

	/* Route the Dekel PLL to the DDI: select the MG clock, then ungate the TC port clock. */
	hal_write_reg(GEN12_DDI_CLK_SEL(port), GEN12_DDI_CLK_SEL_MG);
	hal_rmw_reg(GEN12_DPCLKA_CFGCR0, GEN12_DPCLKA_TC_CLK_OFF(tc), 0);

	dkl_active[tc] = true;
	INFO("iegd: TGL TC%u Dekel PLL locked for %u kHz x%u (refclk %u kHz)\n", tc + 1, config->link_rate,
		 config->lane_count, dkl_ref_clock_khz(dssm));
	return 0;

err_put:
	/* A re-init for a new link rate keeps its claim until tgl_dkl_phy_disable(). */
	if (!was_active) {
		tgl_tc_port_put(port, TGL_TC_USER_PHY);
	}
	return ret;
}

/**
 * dkl_program_dp_mode - Program the Dekel DP lane mode for a fixed-connection port
 * @tc: Dekel port index (0 = DDI 3)
 * @lane_count: 1, 2 or 4 lanes
 *
 * Fixed connections use the "no pin assignment" case of i915 icl_program_mg_dp_mode().
 * Applies the read-back check of WA_14018221282.
 */
static void dkl_program_dp_mode(u8 tc, u8 lane_count)
{
	const u32 clear = GEN12_DKL_DP_MODE_X1 | GEN12_DKL_DP_MODE_X2;
	u32 ln0 = dkl_read(tc, dkl_lane_off(GEN12_DKL_DP_MODE_LN0, 0)) & ~clear;
	u32 ln1 = dkl_read(tc, dkl_lane_off(GEN12_DKL_DP_MODE_LN0, 1)) & ~clear;

	if (lane_count == 1) {
		ln1 |= GEN12_DKL_DP_MODE_X1;
	} else {
		ln0 |= GEN12_DKL_DP_MODE_X2;
		ln1 |= GEN12_DKL_DP_MODE_X2;
	}

	dkl_write(tc, dkl_lane_off(GEN12_DKL_DP_MODE_LN0, 0), ln0);
	dkl_write(tc, dkl_lane_off(GEN12_DKL_DP_MODE_LN0, 1), ln1);
	if (ln0 != dkl_read(tc, dkl_lane_off(GEN12_DKL_DP_MODE_LN0, 0))) {
		dkl_write(tc, dkl_lane_off(GEN12_DKL_DP_MODE_LN0, 0), ln0);
	}
	if (ln1 != dkl_read(tc, dkl_lane_off(GEN12_DKL_DP_MODE_LN0, 1))) {
		dkl_write(tc, dkl_lane_off(GEN12_DKL_DP_MODE_LN0, 1), ln1);
	}
}

int tgl_dkl_phy_dp_set_signal_levels(struct iegd_device *iegd_dev, u8 port, u8 voltage_swing, u8 pre_emphasis,
									 u8 lane_count, u32 link_rate_khz)
{
	const struct dkl_trans_entry *table = link_rate_khz > 270000 ? dkl_trans_dp_hbr2 : dkl_trans_dp_hbr;
	const struct dkl_trans_entry *level = NULL;
	const u32 drive_mask =
		GEN12_DKL_TX_PRESHOOT_COEFF_MASK | GEN12_DKL_TX_DE_EMPHASIS_COEFF_MASK | GEN12_DKL_TX_VSWING_CONTROL_MASK;
	u32 drive = 0;
	u8 tc = 0;
	u8 lane = 0;

	if (!iegd_dev || !tgl_port_is_tc(port) || port >= iegd_dev->platform_desc->num_ddi_ports ||
		GEN12_TC_PORT(port) >= TGL_NUM_TC_PORTS || (lane_count != 1 && lane_count != 2 && lane_count != 4) ||
		(link_rate_khz != 162000 && link_rate_khz != 270000 && link_rate_khz != 540000)) {
		return -EINVAL;
	}
	tc = (u8)GEN12_TC_PORT(port);
	if (!dkl_active[tc]) {
		ERR("iegd: TGL TC%u: signal levels requested before the Dekel PHY was initialized\n", tc + 1);
		return -EINVAL;
	}

	/*
	 * Link training reports the negotiated lane count here, after the PHY was
	 * initialized with the sink's maximum, so assign the FIA lanes to match.
	 */
	if (tgl_tc_port_set_lane_count(port, lane_count)) {
		return -EIO;
	}

	/* Needs DDI IO power, which is on by the time link training runs (i915 programs DP_MODE after it too). */
	dkl_program_dp_mode(tc, lane_count);

	level = &table[gen12_dp_vs_pe_to_index(voltage_swing, pre_emphasis)];
	drive = GEN12_DKL_TX_PRESHOOT_COEFF(level->preshoot) | GEN12_DKL_TX_DE_EMPHASIS_COEFF(level->de_emphasis) |
			GEN12_DKL_TX_VSWING_CONTROL(level->vswing);

	/* Each Dekel lane block drives two DP lanes through DPCNTL0/DPCNTL1; one level applies to all. */
	for (lane = 0; lane < 2; lane++) {
		dkl_write(tc, dkl_lane_off(GEN12_DKL_TX_PMD_LANE_SUS_LN0, lane), 0);
		dkl_rmw(tc, dkl_lane_off(GEN12_DKL_TX_DPCNTL0_LN0, lane), drive_mask, drive);
		dkl_rmw(tc, dkl_lane_off(GEN12_DKL_TX_DPCNTL1_LN0, lane), drive_mask, drive);
		dkl_rmw(tc, dkl_lane_off(GEN12_DKL_TX_DPCNTL2_LN0, lane), GEN12_DKL_TX_DP20BITMODE, 0);
	}
	return 0;
}

void tgl_dkl_phy_disable(struct iegd_device *iegd_dev, u8 port)
{
	u8 tc = 0;

	if (!iegd_dev || !tgl_port_is_tc(port) || port >= iegd_dev->platform_desc->num_ddi_ports ||
		GEN12_TC_PORT(port) >= TGL_NUM_TC_PORTS) {
		return;
	}
	tc = (u8)GEN12_TC_PORT(port);
	if (!dkl_active[tc]) {
		return;
	}

	/* Gate the clock before stopping the PLL, then hand the PHY back. */
	hal_rmw_reg(GEN12_DPCLKA_CFGCR0, 0, GEN12_DPCLKA_TC_CLK_OFF(tc));
	hal_write_reg(GEN12_DDI_CLK_SEL(port), GEN12_DDI_CLK_SEL_NONE);
	(void)dkl_pll_disable(tc);
	tgl_tc_port_put(port, TGL_TC_USER_PHY);
	dkl_active[tc] = false;
}

#endif /* IEGD_ENABLE_TGL_DKL */

/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "display/dp_platform.h"
#include "display/tgl_phy.h"
#include "regs/cmn_display_regs.h"

#if IEGD_ENABLE_TGL
#define TGL_AUX_POWER_TIMEOUT_US 1000

static int tgl_aux_get_regs(struct iegd_device *iegd_dev, u8 port, u32 *ctl_reg, u32 *data0_reg)
{
	if (!ctl_reg || !data0_reg) {
		return -EINVAL;
	}
	if (port >= iegd_dev->platform_desc->num_ddi_ports) {
		return -EOPNOTSUPP;
	}

	*ctl_reg = GEN12_DDI_AUX_CTL(port);
	*data0_reg = GEN12_DDI_AUX_DATA_0(port);
	return 0;
}

static int tgl_aux_init(struct iegd_device *iegd_dev, u8 port)
{
	u32 ctl = 0;
	int ret = 0;

	if (port >= iegd_dev->platform_desc->num_ddi_ports) {
		return -EOPNOTSUPP;
	}

	if (tgl_port_is_tc(port)) {
		/*
		 * Dekel PHY AUX: display must own the PHY, and the AUX channel must be
		 * routed to the PHY rather than to Thunderbolt IO, before AUX power.
		 */
		ret = tgl_tc_port_get(port, TGL_TC_USER_AUX);
		if (ret) {
			return ret;
		}
		hal_rmw_reg(GEN12_DDI_AUX_CTL(port), GEN12_DDI_AUX_CTL_TBT_IO, 0);
	}

	hal_rmw_reg(GEN12_PWR_WELL_CTL_AUX2, 0, GEN12_AUX_IO_POWER_REQUEST(port));
	ret = hal_wait_us(GEN12_PWR_WELL_CTL_AUX2, GEN12_AUX_IO_POWER_STATE(port), GEN12_AUX_IO_POWER_STATE(port),
					  TGL_AUX_POWER_TIMEOUT_US, &ctl);
	if (ret) {
		hal_rmw_reg(GEN12_PWR_WELL_CTL_AUX2, GEN12_AUX_IO_POWER_REQUEST(port), 0);
		oal_udelay(10);
		ERR("iegd: TGL AUX DDI-%c IO power-up timed out (AUX2=0x%08x)\n", 'A' + port, ctl);
		tgl_tc_port_put(port, TGL_TC_USER_AUX);
		return -ETIMEDOUT;
	}

	if (tgl_port_is_tc(port)) {
		/* As in i915 a uC-health timeout is not fatal, but an all-ones PHY (TC-cold) is. */
		ret = tgl_dkl_wait_uc_health(port);
		if (ret == -EIO) {
			hal_rmw_reg(GEN12_PWR_WELL_CTL_AUX2, GEN12_AUX_IO_POWER_REQUEST(port), 0);
			oal_udelay(10);
			ERR("iegd: TGL AUX DDI-%c: Dekel PHY reads all-ones (TC-cold)\n", 'A' + port);
			tgl_tc_port_put(port, TGL_TC_USER_AUX);
			return ret;
		}
	}

	hal_write_reg(GEN12_DDI_AUX_CTL(port), GEN12_DDI_AUX_CTL_DONE | GEN12_DDI_AUX_CTL_TIMEOUT_ERROR |
											   GEN12_DDI_AUX_CTL_RECEIVE_ERROR | GEN12_DDI_AUX_SYNC_PULSES(31));
	return 0;
}

static void tgl_aux_fini(struct iegd_device *iegd_dev, u8 port)
{
	if (port >= iegd_dev->platform_desc->num_ddi_ports) {
		return;
	}

	hal_rmw_reg(GEN12_PWR_WELL_CTL_AUX2, GEN12_AUX_IO_POWER_REQUEST(port), 0);
	oal_udelay(10);
	if (tgl_port_is_tc(port)) {
		tgl_tc_port_put(port, TGL_TC_USER_AUX);
	}
}

static u32 tgl_aux_transaction_control(u8 port)
{
	UNUSED_VAR(port);
	return GEN12_DDI_AUX_TIMEOUT_4000US | GEN12_DDI_AUX_SYNC_PULSES(31);
}

const struct iegd_display_dp_ops iegd_display_dp_tgl_ops = {
	.aux_get_regs = tgl_aux_get_regs,
	.aux_init = tgl_aux_init,
	.aux_fini = tgl_aux_fini,
	.aux_transaction_control = tgl_aux_transaction_control,
	.aux_before_ddi_io = true,
	.aux_data_stride = GEN12_DDI_AUX_DATA_STRIDE,
	/* Hardware reply timer is 4000 us; poll well past it (see AUX_TIMEOUT_US). */
	.aux_transaction_timeout_us = 10000,
};
#else
const struct iegd_display_dp_ops iegd_display_dp_tgl_ops = {0};
#endif

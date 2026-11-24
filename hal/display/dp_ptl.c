/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "display/dp_platform.h"
#include "regs/cmn_display_regs.h"

#define PTL_AUX_SYNC_PULSES 31
#define PTL_AUX_POWER_TIMEOUT_US 2000

static int ptl_aux_get_regs(struct iegd_device *iegd_dev, u8 port, u32 *ctl_reg, u32 *data0_reg)
{
	UNUSED_VAR(iegd_dev);
	if (!ctl_reg || !data0_reg) {
		return -EINVAL;
	}
	*ctl_reg = PORT_AUX_CTL(port);
	*data0_reg = PORT_AUX_DATA(port, 0);
	return 0;
}

static int ptl_aux_init(struct iegd_device *iegd_dev, u8 port)
{
	u32 ctl = PORT_AUX_CTL_DONE | PORT_AUX_CTL_TIMEOUT_ERROR | PORT_AUX_CTL_RECEIVE_ERROR | PORT_AUX_CTL_PHY_POWER_REQ |
			  PORT_AUX_CTL_SYNC_PULSES(PTL_AUX_SYNC_PULSES);

	UNUSED_VAR(iegd_dev);

	hal_write_reg(PORT_AUX_CTL(port), ctl);
	if (hal_wait_us(PORT_AUX_CTL(port), PORT_AUX_CTL_PHY_POWER_STATE, PORT_AUX_CTL_PHY_POWER_STATE,
					PTL_AUX_POWER_TIMEOUT_US, &ctl)) {
		ERR("iegd: AUX DDI-%c PHY power-up timeout (CTL=0x%08x)\n", 'A' + port, ctl);
		return -ETIMEDOUT;
	}
	return 0;
}

static u32 ptl_aux_transaction_control(u8 port)
{
	UNUSED_VAR(port);
	return PORT_AUX_CTL_TIMEOUT_1600US | PORT_AUX_CTL_PHY_POWER_REQ | PORT_AUX_CTL_SYNC_PULSES(PTL_AUX_SYNC_PULSES);
}

const struct iegd_display_dp_ops iegd_display_dp_ptl_ops = {
	.aux_get_regs = ptl_aux_get_regs,
	.aux_init = ptl_aux_init,
	.aux_transaction_control = ptl_aux_transaction_control,
	.aux_data_stride = 4,
	/* Hardware reply timer is 1600 us; poll well past it (see AUX_TIMEOUT_US). */
	.aux_transaction_timeout_us = 10000,
};

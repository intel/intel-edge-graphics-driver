/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Intel Corporation
 *
 * Tiger Lake PHY dispatch: DDI-A to DDI-C go to the combo PHY (combo_tgl.c),
 * DDI 3 and above to the Dekel PHY (dkl_tgl.c).  Each is optional; the stubs in
 * tgl_phy.h answer for one that is not built in.
 */

#include "oal.h"
#include "hal.h"
#include "display/phy.h"
#include "display/phy_platform.h"
#include "display/tgl_phy.h"

/**
 * gen12_dp_vs_pe_to_index - Map DP training levels to a Gen12 signal entry
 * @voltage_swing: Requested voltage swing level (0-3)
 * @pre_emphasis: Requested pre-emphasis level (0-3)
 *
 * Return: Signal-table index; invalid pairs use maximum swing without
 * pre-emphasis (index 9).
 */
int gen12_dp_vs_pe_to_index(u8 voltage_swing, u8 pre_emphasis)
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

static int phy_pre_init_tgl(struct iegd_device *iegd_dev) { return tgl_combo_phy_pre_init(iegd_dev); }

static int phy_init_tgl(const struct phy_config *config)
{
	if (config && config->device && tgl_port_is_tc(config->port)) {
		return tgl_dkl_phy_init(config);
	}
	return tgl_combo_phy_init(config);
}

static int phy_dp_set_signal_levels_tgl(struct iegd_device *iegd_dev, u8 port, u8 voltage_swing, u8 pre_emphasis,
										u8 lane_count, u32 link_rate_khz)
{
	if (tgl_port_is_tc(port)) {
		return tgl_dkl_phy_dp_set_signal_levels(iegd_dev, port, voltage_swing, pre_emphasis, lane_count, link_rate_khz);
	}
	return tgl_combo_phy_dp_set_signal_levels(iegd_dev, port, voltage_swing, pre_emphasis, lane_count, link_rate_khz);
}

static void phy_disable_tgl(struct iegd_device *iegd_dev, u8 port)
{
	if (iegd_dev && tgl_port_is_tc(port)) {
		tgl_dkl_phy_disable(iegd_dev, port);
		return;
	}
	tgl_combo_phy_disable(iegd_dev, port);
}

const struct iegd_display_phy_ops iegd_display_phy_tgl_ops = {
	.phy_pre_init = phy_pre_init_tgl,
	.phy_init = phy_init_tgl,
	.phy_dp_set_signal_levels = phy_dp_set_signal_levels_tgl,
	.phy_disable = phy_disable_tgl,
};

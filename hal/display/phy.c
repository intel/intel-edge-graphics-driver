// SPDX-License-Identifier: MIT
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * Display PHY (Physical Layer) dispatcher
 * Routes PHY initialization, DP signal levels and disable to the platform's
 * PHY backend (phy_ptl.c, phy_tgl.c) through &iegd_display_phy_ops.
 */

#include "oal.h"
#include "iegd.h"
#include "hal.h"
#include "display/phy.h"
#include "display/phy_platform.h"
#include "regs/cmn_display_regs.h"

/**
 * phy_dp_set_signal_levels - Program platform PHY drive strength for DP training
 * @iegd_dev: Device context owning the PHY
 * @port: DDI port number
 * @vs:   Voltage swing level (0-3)
 * @pe:   Pre-emphasis level (0-3, subject to VS+PE ≤ 3)
 * @lane_count: Number of active DP lanes
 * @link_rate_khz: DP symbol clock in kHz
 *
 * Dispatches to the platform's combo PHY or CX0 signal-level backend.
 *
 * Return: 0 on success, -EINVAL if @iegd_dev is NULL, or a negative error
 * code from the backend.
 */
int phy_dp_set_signal_levels(struct iegd_device *iegd_dev, u8 port, u8 vs, u8 pe, u8 lane_count, u32 link_rate_khz)
{
	if (!iegd_dev) {
		ERR("iegd: PHY signal levels requested without a device\n");
		return -EINVAL;
	}
	return iegd_dev->platform_desc->display_phy_ops->phy_dp_set_signal_levels(iegd_dev, port, vs, pe, lane_count,
																			  link_rate_khz);
}

/**
 * phy_init - Initialize PHY and PLL for display output
 * @config: PHY configuration parameters
 *
 * Dispatches clock and lane initialization to the platform PHY backend.
 *
 * Return: 0 on success, -EINVAL if @config or its device is NULL, or a
 * negative error code from the backend.
 */
int phy_init(const struct phy_config *config)
{
	if (!config || !config->device) {
		ERR("iegd: PHY init requested without a config or device\n");
		return -EINVAL;
	}
	return config->device->platform_desc->display_phy_ops->phy_init(config);
}

/**
 * phy_pre_init - Initialize platform PHY analog state before power wells
 * @iegd_dev: Device context owning the PHYs
 *
 * Return: 0 on success, negative error code on failure.
 */
int phy_pre_init(struct iegd_device *iegd_dev)
{
	const struct iegd_display_phy_ops *ops = NULL;

	if (!iegd_dev || !iegd_dev->platform_desc || !iegd_dev->platform_desc->display_phy_ops) {
		return -EINVAL;
	}

	ops = iegd_dev->platform_desc->display_phy_ops;
	return ops->phy_pre_init ? ops->phy_pre_init(iegd_dev) : 0;
}

/**
 * phy_disable - Disable PHY
 * @iegd_dev: Device context owning the PHY
 * @port: DDI port number
 *
 * Disables the selected PHY backend for the specified platform/port during cleanup.
 */
void phy_disable(struct iegd_device *iegd_dev, u8 port)
{
	if (!iegd_dev) {
		return;
	}
	iegd_dev->platform_desc->display_phy_ops->phy_disable(iegd_dev, port);
}

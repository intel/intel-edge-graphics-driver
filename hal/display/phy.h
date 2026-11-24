/* SPDX-License-Identifier: MIT */
/*
 * SPDX-FileCopyrightText: Copyright © 2025 Intel Corporation
 *
 * Display PHY (Physical Layer) Management
 * C10 PHY and PLL initialization for display output
 *
 * Platform PHY port assignments (IEGD port numbering: A=0, B=1, TC1=2, TC2=3):
 *   PTL (Panther Lake): port A (0) = C10; ports B, TC1, TC2 (1-3) = C20
 *   WCL (Wildcat Lake): ports A, B (0-1) = C10; ports TC1, TC2 (2-3) = C20
 */

#ifndef _DISPLAY_PHY_H_
#define _DISPLAY_PHY_H_

#include "iegd.h"

/**
 * struct phy_config - PHY configuration parameters
 * @platform: Platform identifier (from iegd_device.platform)
 * @device: Device owning the PHY and shared DPLL state
 * @port: DDI port number (0=A, 1=B, etc.)
 * @lane_count: Number of lanes to use (1, 2, or 4)
 * @pxl_clk_khz: Pixel clock in kHz
 * @link_rate: Link rate for DP (or HDMI TMDS clock)
 * @is_dp: true for DisplayPort, false for HDMI
 * @voltage_swing: DP voltage swing level (0-3)
 * @pre_emphasis: DP pre-emphasis level (0-3)
 */
struct phy_config
{
	enum iegd_platform platform;
	struct iegd_device *device;
	u8 port;
	u8 lane_count;
	u32 pxl_clk_khz;
	u32 link_rate;
	bool is_dp;
	u8 voltage_swing;
	u8 pre_emphasis;
};

struct iegd_display_phy_info;

#if IEGD_ENABLE_PTL
/**
 * iegd_port_is_c10 - Determine whether a port uses the C10 PHY backend
 * @iegd_dev: IEGD device
 * @port: DDI port index
 *
 * Return: true if the port uses the C10 backend, otherwise false.
 */
bool iegd_port_is_c10(const struct iegd_device *iegd_dev, u8 port);

/**
 * iegd_port_is_c20 - Determine whether a port uses the C20 PHY backend
 * @iegd_dev: IEGD device
 * @port: DDI port index
 *
 * Return: true if the port uses the C20 backend, otherwise false.
 */
bool iegd_port_is_c20(const struct iegd_device *iegd_dev, u8 port);
#else
/* C10/C20 PHYs exist only on PTL-family platforms (implemented in phy_ptl.c). */
static inline bool iegd_port_is_c10(const struct iegd_device *iegd_dev, u8 port) { return false; }

static inline bool iegd_port_is_c20(const struct iegd_device *iegd_dev, u8 port) { return false; }
#endif /* IEGD_ENABLE_PTL */

/**
 * phy_pre_init - Initialize platform PHY analog state before power wells
 * @iegd_dev: Device context owning the PHYs
 *
 * Return: 0 on success, negative error code on failure.
 */
int phy_pre_init(struct iegd_device *iegd_dev);

#endif /* _DISPLAY_PHY_H_ */

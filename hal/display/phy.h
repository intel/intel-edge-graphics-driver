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
 * iegd_port_is_c10 - Test whether a port uses the C10 PHY on the given platform
 * @platform: Platform identifier from iegd_device
 * @port: DDI port number (0=A, 1=B, 2=TC1, 3=TC2)
 *
 * Returns true when the port is wired to the C10 (Synopsys) PHY on the
 * specified platform.  The boundary differs between PTL and WCL:
 *   PTL: port A only (0)
 *   WCL: ports A and B (0–1)
 */
static inline bool iegd_port_is_c10(enum iegd_platform platform, u8 port)
{
	if (platform == IEGD_PLATFORM_WCL) {
		return port <= 1;
	}
	/* PTL: only port A is C10 */
	return port == 0;
}

/**
 * iegd_port_is_c20 - Test whether a port uses the C20 PHY on the given platform
 * @platform: Platform identifier from iegd_device
 * @port: DDI port number (0=A, 1=B, 2=TC1, 3=TC2)
 */
static inline bool iegd_port_is_c20(enum iegd_platform platform, u8 port) { return !iegd_port_is_c10(platform, port); }

/**
 * struct phy_config - PHY configuration parameters
 * @platform: Platform identifier (from iegd_device.platform)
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
	u8 port;
	u8 lane_count;
	u32 pxl_clk_khz;
	u32 link_rate;
	bool is_dp;
	u8 voltage_swing;
	u8 pre_emphasis;
};

/**
 * phy_init - Initialize PHY and PLL for display output
 * @config: PHY configuration parameters
 *
 * Initializes the C10 PHY and MPLLB PLL for the specified port.
 * For HDMI, this configures the TMDS clock and enables the PHY lanes.
 *
 * Return: 0 on success, negative error code on failure
 */
int phy_init(const struct phy_config *config);

/**
 * phy_disable - Disable PHY
 * @platform: Platform identifier (from iegd_device.platform)
 * @port: DDI port number
 *
 * Disables the selected PHY backend for the specified platform/port during cleanup.
 */
void phy_disable(enum iegd_platform platform, u8 port);

/**
 * intel_cx0_powerdown_change_sequence - Change PHY lane power state
 * @port: DDI port number
 * @lane_mask: Bitmask of lanes to transition (use INTEL_CX0_BOTH_LANES for all)
 * @state: Target powerdown state (e.g. XELPDP_P0_STATE_ACTIVE, XELPDP_P2_STATE_RESET)
 *
 * Return: 0 on success, -ETIMEDOUT if a lane msgbus or powerdown update poll
 * times out.
 */
int intel_cx0_powerdown_change_sequence(u8 port, u8 lane_mask, u8 state);

/*
 * C20 PHY SRAM indirect-write gateway registers (accessed via CX0 message bus).
 * To write a 16-bit value to a C20 SRAM address:
 *   1. write high byte of addr → PHY_C20_WR_ADDRESS_H (uncommitted)
 *   2. write low  byte of addr → PHY_C20_WR_ADDRESS_L (uncommitted)
 *   3. write high byte of data → PHY_C20_WR_DATA_H    (uncommitted)
 *   4. write low  byte of data → PHY_C20_WR_DATA_L    (committed)
 * Addresses sourced from i915 intel_cx0_phy_regs.h.
 */
#define PHY_C20_WR_ADDRESS_L 0xC02
#define PHY_C20_WR_ADDRESS_H 0xC03
#define PHY_C20_WR_DATA_L 0xC04
#define PHY_C20_WR_DATA_H 0xC05

/*
 * CX0 TX drive-strength override registers (PHY VDR mailbox address space).
 * Used to set DP voltage-swing and pre-emphasis levels during link training.
 *
 * From i915/intel_cx0_phy_regs.h:
 *   PHY_CX0_VDROVRD_CTL(lane, tx, ctrl) = 0xD80 + ((lane ^ tx) * 0x10) + ctrl
 *     ctrl 0 = pre_cursor, ctrl 1 = vswing, ctrl 2 = post_cursor
 *   PHY_C10_VDR_OVRD (0xD71): bit 0=TX1 enable, bit 2=TX2 enable
 */
#define PHY_CX0_VDROVRD_BASE 0xD80u
#define PHY_CX0_VDROVRD_CTL(lane, tx, ctrl) ((u16)(PHY_CX0_VDROVRD_BASE + (((lane) ^ (tx)) * 0x10u) + (ctrl)))
#define PHY_CX0_VDROVRD_LEVEL_MASK 0x3fu
#define PHY_C10_VDR_OVRD 0xD71u
#define PHY_C10_VDR_OVRD_TX1_EN 0x01u /* bit 0 */
#define PHY_C10_VDR_OVRD_TX2_EN 0x04u /* bit 2 */

/* Declare phy function for setting DP TX signal levels */
int phy_dp_set_signal_levels(enum iegd_platform platform, u8 port, u8 vs, u8 pe, u32 link_rate_khz);

#endif /* _DISPLAY_PHY_H_ */
